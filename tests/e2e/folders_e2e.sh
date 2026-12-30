#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# End-to-end: music folders through the network admin path (admin.folders.* over a paired control channel)
# on a Core whose roots are NOT fixed by FIDENNE_MUSIC_ROOTS (settings.json roots, C-02, wired to the admin
# RPC through RootsAdapter). Browse, add by dir_id and by cand_id, list, remove, the refusals a network caller
# gets (the base itself, a link out of the base, exists, overlaps, listener), persistence across a restart,
# CLI parity, and the desktop-app host rule (a folder added locally becomes a base). Last, on a fresh Core: folder names
# settings.json cannot hold (not UTF-8), at first start, over the network and from the shell.
# Needs root (adds a test address to lo) and a -DFIDENNE_TEST_HOOKS=ON build: FIDENNE_TEST_DETECT_BASES points
# folder detection at a fixture "NAS" instead of /nas, /srv, /mnt ...
# Usage: tests/e2e/folders_e2e.sh <build-dir> [work-dir]
set -uo pipefail
BUILD=$(cd "${1:?usage: folders_e2e.sh <build-dir> [work-dir]}" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
LAN_IP=${FIDENNE_E2E_LAN_IP:-10.77.0.2}
PORT=${FIDENNE_E2E_PORT:-19420}
WORK=${2:-/tmp/fidenne-folders-e2e${FIDENNE_E2E_PORT:+-$FIDENNE_E2E_PORT}}
. "$HERE/pair_lib.sh"

grep -q FIDENNE_TEST_DETECT_BASES "$BUILD/fidenne-cored" || { echo "folders_e2e: needs a -DFIDENNE_TEST_HOOKS=ON build" >&2; exit 2; }
rm -rf "$WORK"; mkdir -p "$WORK/config"
export FIDENNE_CONFIG_DIR="$WORK/config"
NAS="$WORK/nas"; OUT="$WORK/outside"
CORE="$BUILD/fidenne-core"; CLIENT="$BUILD/fidenne-core-client"
PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); echo "PASS  $*"; }
bad()  { FAIL=$((FAIL+1)); echo "FAIL  $*"; }
check(){ local name=$1; shift; if "$@"; then ok "$name"; else bad "$name"; fi; }
jq_()  { python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
wav()  { mkdir -p "$(dirname "$1")"; python3 - "$1" "$2" <<'PY'
import struct,sys
n=4410+int(sys.argv[2]); d=b'\0\0'*n*2
open(sys.argv[1],'wb').write(b'RIFF'+struct.pack('<I',36+len(d))+b'WAVEfmt '+struct.pack('<IHHIIHH',16,1,2,44100,44100*4,4,16)+b'data'+struct.pack('<I',len(d))+d)
PY
}
files_hash() { (cd "$WORK" && find nas outside -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum | cut -c1-64); }
CORE_PID=
start_core() {   # extra env as arguments: VAR=value ...
  env FIDENNE_SERVE_ENABLED=true FIDENNE_PORT=$PORT FIDENNE_TEST_DETECT_BASES="$NAS" FIDENNE_ROOT_PROBE_SEC=5 "$@" \
    "$BUILD/fidenne-cored" >> "$WORK/cored.log" 2>&1 &
  CORE_PID=$!
  for _ in $(seq 1 50); do "$CORE" status --quiet && return 0; sleep 0.2; done
  return 1
}
stop_core() { [ -n "$CORE_PID" ] && { kill -TERM $CORE_PID; wait $CORE_PID 2>/dev/null; }; CORE_PID=; }
call() { local a=${3:-}; [ -n "$a" ] || a='{}'; "$CLIENT" --state "$WORK/$1.json" call "$2" "$a" 2>/dev/null; }   # dev, word, args json
data() { jq_ "d.get('data',{})$1"; }                                               # reads a reply on stdin
res()  { jq_ "d.get('result','') + ':' + d.get('code','')"; }
child(){ jq_ "[x['dir_id'] for x in d['data']['dirs'] if x['label']=='$1'][0] if d.get('result')=='ok' and [x for x in d['data']['dirs'] if x['label']=='$1'] else ''"; }
wait_tracks() {   # dev, expected total tracks over admin.folders.list, all online
  for _ in $(seq 1 100); do
    local r; r=$(call "$1" admin.folders.list)
    [ "$(jq_ "sum(f['tracks'] for f in d['data']['folders'])==$2 and all(f['state']=='online' for f in d['data']['folders'])" <<<"$r")" = True ] && return 0
    sleep 0.2
  done; return 1
}

echo "== setup"
LAN_ADDED=0
ip addr add "$LAN_IP/32" dev lo 2>/dev/null && LAN_ADDED=1
trap 'stop_core; [ "$LAN_ADDED" = 1 ] && ip addr del "$LAN_IP/32" dev lo 2>/dev/null; true' EXIT
wav "$NAS/vol1/music/a.wav" 1; wav "$NAS/vol1/music/b.wav" 2
wav "$NAS/vol1/Jazz Music/c.wav" 3
mkdir -p "$NAS/vol1/photos" "$NAS/other/inner"; echo x > "$NAS/vol1/photos/p.jpg"
wav "$OUT/private/x.wav" 4
ln -s "$NAS/other/inner" "$NAS/vol1/link"          # inside the base for now (a folder not listed beside it)
H0=$(files_hash)
start_core || { bad "daemon start"; tail -30 "$WORK/cored.log"; exit 1; }
ok "daemon started without FIDENNE_MUSIC_ROOTS (pid $CORE_PID)"

"$CORE" pair > "$WORK/pair.out" 2>&1 & PP=$!
if pair_wait "$WORK/pair.out" $PP; then R=$("$CLIENT" --state "$WORK/owner.json" pair "$LAN_IP" "$PORT" "$PAIR_CODE" --core-id "$PAIR_CID")
else R='{"error":"harness_pair_output_incomplete"}'; fi
kill $PP 2>/dev/null; wait $PP 2>/dev/null
CID=$PAIR_CID
echo "   $R"
check "first device paired (owner of an unclaimed Core)" grep -q '"paired":true' <<<"$R"
R=$("$CLIENT" --state "$WORK/owner.json" info); check "role owner" grep -q '"role":"owner"' <<<"$R"

echo "== candidates and list (two strong candidates: nothing is added without asking)"
for _ in $(seq 1 50); do R=$(call owner admin.folders.candidates); [ "$(data "['detecting']" <<<"$R")" = False ] && break; sleep 0.2; done
echo "   $(data "" <<<"$R")"
check "candidates: music and Jazz Music, readable, no paths" \
  [ "$(jq_ "sorted(c['label'] for c in d['data']['candidates'])==['Jazz Music','music'] and '$WORK' not in json.dumps(d)" <<<"$R")" = True ]
R=$(call owner admin.folders.list)
check "folders.list: empty, max_folders 32" [ "$(data "['folders']==[] and d['data']['max_folders']==32" <<<"$R")" = True ]

echo "== browse"
TOP=$(call owner admin.folders.browse); echo "   $(data "" <<<"$TOP")"
check "top: the base, parent null, not addable" [ "$(data "['label']=='nas' and d['data']['parent_id'] is None and d['data']['addable']==False" <<<"$TOP")" = True ]
TOP_ID=$(data "['dir_id']" <<<"$TOP")
VOL=$(child vol1 <<<"$TOP")
R=$(call owner admin.folders.browse "{\"dir_id\":\"$VOL\"}"); echo "   $(data "" <<<"$R")"
check "vol1: Jazz Music, link, music, photos; crumbs nas > vol1" \
  [ "$(jq_ "[x['label'] for x in d['data']['dirs']]==['Jazz Music','link','music','photos'] and [c['label'] for c in d['data']['crumbs']]==['nas','vol1'] and d['data']['parent_id']=='$TOP_ID'" <<<"$R")" = True ]
check "no file names, no paths in browse replies" bash -c '! printf "%s" "$0" | grep -qE "a\.wav|p\.jpg|$1"' "$R$TOP" "$WORK"
MUSIC=$(child music <<<"$R"); LINK=$(child link <<<"$R")
check "music: audio_files 2, addable" [ "$(jq_ "[x for x in d['data']['dirs'] if x['label']=='music'][0]['audio_files']==2 and [x for x in d['data']['dirs'] if x['label']=='music'][0]['addable']" <<<"$R")" = True ]

echo "== add / refusals"
R=$(call owner admin.folders.add "{\"dir_id\":\"$TOP_ID\"}"); check "the base itself: outside_base" [ "$(res <<<"$R")" = "refused:outside_base" ]
R=$(call owner admin.folders.add "{\"dir_id\":\"$MUSIC\"}"); echo "   $R"
check "add music by dir_id: ok, scan started" [ "$(data "['scan_started']" <<<"$R")" = True ]
RID=$(data "['root_id']" <<<"$R")
check "music indexed through the new root (2 tracks, online)" wait_tracks owner 2
R=$(call owner admin.folders.add "{\"dir_id\":\"$MUSIC\"}"); check "same folder again: exists" [ "$(res <<<"$R")" = "refused:exists" ]
R=$(call owner admin.folders.add "{\"dir_id\":\"$VOL\"}"); check "its parent: overlaps" [ "$(res <<<"$R")" = "refused:overlaps" ]
rm "$NAS/vol1/link"; ln -s "$OUT" "$NAS/vol1/link"    # the listed link now leads out of the base
R=$(call owner admin.folders.add "{\"dir_id\":\"$LINK\"}"); check "a link retargeted out of the base: outside_base" [ "$(res <<<"$R")" = "refused:outside_base" ]
R=$(call owner admin.folders.browse "{\"dir_id\":\"$LINK\"}"); check "browse through that link: outside_base" [ "$(res <<<"$R")" = "refused:outside_base" ]
R=$(call owner admin.folders.browse "{\"dir_id\":\"$VOL\"}")
check "the escaping link is no longer listed; music shows its root_id" \
  [ "$(jq_ "'link' not in [x['label'] for x in d['data']['dirs']] and [x for x in d['data']['dirs'] if x['label']=='music'][0]['root_id']=='$RID'" <<<"$R")" = True ]
R=$(call owner admin.folders.candidates)
JAZZ=$(jq_ "[c['cand_id'] for c in d['data']['candidates'] if c['label']=='Jazz Music'][0]" <<<"$R")
check "the added folder is no longer a candidate" [ "$(jq_ "[c['label'] for c in d['data']['candidates']]==['Jazz Music']" <<<"$R")" = True ]
R=$(call owner admin.folders.add "{\"cand_id\":\"$JAZZ\"}"); check "add Jazz Music by cand_id" [ "$(res <<<"$R")" = "ok:" ]
check "3 tracks over two roots" wait_tracks owner 3
R=$(call owner admin.folders.list); echo "   $(data "" <<<"$R")"
check "folders.list: labels only, no paths, not auto-added, not locked" \
  [ "$(jq_ "sorted(f['label'] for f in d['data']['folders'])==['Jazz Music','music'] and all(not f['auto_added'] and not f['locked'] and 'path' not in f for f in d['data']['folders']) and '$WORK' not in json.dumps(d)" <<<"$R")" = True ]
R=$(call owner admin.health); check "admin.health: 2 roots online, 3 tracks" [ "$(data "['roots_online']==2 and d['data']['tracks']==3 and d['data']['roots_unreadable']==0" <<<"$R")" = True ]
R=$("$CORE" folders list); echo "$R" | sed 's/^/   /'
check "CLI parity: the shell sees both roots with their paths" bash -c 'grep -qF "$1" <<<"$0" && grep -qF "Jazz Music" <<<"$0"' "$R" "$NAS/vol1/music"
R=$(call owner admin.settings.set '{"values":{"rescan_interval_min":60}}')
check "rescan_interval_min applies live (restart_required [])" [ "$(data "['restart_required']==[]" <<<"$R")" = True ]
R=$(call owner admin.rescan); check "admin.rescan answers" [ "$(res <<<"$R")" = "ok:" ]

echo "== a listener cannot manage folders"
R=$(call owner admin.pairing.open '{"role":"listener"}'); CODE=$(data "['code']" <<<"$R")
R=$("$CLIENT" --state "$WORK/listener.json" pair "$LAN_IP" "$PORT" "$CODE" --core-id "$CID"); echo "   $R"
check "listener paired through admin.pairing.open" grep -q '"paired":true' <<<"$R"
R=$(call listener admin.folders.list); check "listener: folders.list forbidden" [ "$(res <<<"$R")" = "refused:forbidden" ]
R=$(call listener admin.folders.add "{\"dir_id\":\"$VOL\"}"); check "listener: folders.add forbidden" [ "$(res <<<"$R")" = "refused:forbidden" ]

echo "== restart: roots persist (settings.json)"
stop_core; start_core && ok "daemon restarted" || bad "daemon restart"
check "both roots back, 3 tracks online" wait_tracks owner 3

echo "== missing folder"
mv "$NAS/vol1/music" "$WORK/away"
call owner admin.rescan >/dev/null
for _ in $(seq 1 50); do
  R=$(call owner admin.folders.list)
  [ "$(jq_ "any(f['root_id']=='$RID' and f['state']=='offline' and f.get('reason')=='unreachable' for f in d['data']['folders'])" <<<"$R")" = True ] && break
  sleep 0.2
done
check "missing folder: reason without path" [ "$(jq_ "any(f['root_id']=='$RID' and f.get('reason')=='unreachable' for f in d['data']['folders']) and '$WORK' not in json.dumps(d) and all('path' not in f for f in d['data']['folders'])" <<<"$R")" = True ]
check "CLI: offline reason in brackets" grep -qF '[unreachable]' <<<"$("$CORE" folders list)"
mv "$WORK/away" "$NAS/vol1/music"
call owner admin.rescan >/dev/null
check "folder back online" wait_tracks owner 3
R=$(call owner admin.folders.list)
check "online: no reason" [ "$(jq_ "all('reason' not in f for f in d['data']['folders'])" <<<"$R")" = True ]

echo "== remove"
R=$(call owner admin.folders.remove "{\"root_id\":\"$RID\"}"); echo "   $R"
check "remove music: removed_tracks 2" [ "$(data "['removed_tracks']" <<<"$R")" = 2 ]
check "1 root, 1 track left" wait_tracks owner 1
R=$(call owner admin.folders.remove "{\"root_id\":\"$RID\"}"); check "remove again: not_found" [ "$(res <<<"$R")" = "refused:not_found" ]

echo "== desktop-app host: a folder added locally becomes a base"
stop_core; start_core FIDENNE_HOST_TYPE=app && ok "daemon restarted as the desktop-app host" || bad "daemon restart (app host)"
R=$("$CORE" folders add "$OUT"); echo "   $R"
check "CLI adds a folder outside the detection bases" grep -q "Added" <<<"$R"
TOP=$(call owner admin.folders.browse); echo "   $(data "" <<<"$TOP")"
check "two bases: synthetic top level (empty label) lists nas and outside" \
  [ "$(jq_ "d['data']['label']=='' and sorted(x['label'] for x in d['data']['dirs'])==['nas','outside']" <<<"$TOP")" = True ]
OUTD=$(child outside <<<"$TOP"); TOP_ID=$(data "['dir_id']" <<<"$TOP")
R=$(call owner admin.folders.browse "{\"dir_id\":\"$OUTD\"}")
check "a base's parent_id is the top level" [ "$(data "['parent_id']=='$TOP_ID'" <<<"$R")" = True ]
PRIV=$(child private <<<"$R")
R=$(call owner admin.folders.add "{\"dir_id\":\"$PRIV\"}"); check "a folder inside that root: overlaps" [ "$(res <<<"$R")" = "refused:overlaps" ]
R=$(call owner admin.folders.add "{\"dir_id\":\"$OUTD\"}"); check "that root itself: exists" [ "$(res <<<"$R")" = "refused:exists" ]

echo "== music files untouched"
stop_core
check "fixture files unchanged (content hash)" [ "$(files_hash)" = "$H0" ]
check "no path or folder name in the log" bash -c '! grep -qF -e "Jazz Music" -e "$1" -e "$2" "$3"' _ "$NAS" "$OUT" "$WORK/cored.log"

echo "== folder names that are not UTF-8 (a fresh Core; the only music folder detection finds has one)"
BADN=$(printf 'caf\351 music'); NAS2="$WORK/nas2"
export FIDENNE_CONFIG_DIR="$WORK/config2"; mkdir -p "$FIDENNE_CONFIG_DIR"
wav "$NAS2/$BADN/a.wav" 5; ln -s "$NAS2/$BADN" "$NAS2/plain-link"
alive() { kill -0 "$CORE_PID" 2>/dev/null && return 0; wait "$CORE_PID"; echo "   the daemon ended with exit code $?"; return 1; }
detected() { for _ in $(seq 1 50); do grep -q detect_done "$WORK/cored.log2" && return 0; alive || return 1; sleep 0.2; done; return 1; }
start2() { : > "$WORK/cored.log2"; env FIDENNE_SERVE_ENABLED=true FIDENNE_PORT=$PORT FIDENNE_TEST_DETECT_BASES="$NAS2" "$BUILD/fidenne-cored" >> "$WORK/cored.log2" 2>&1 & CORE_PID=$!
  for _ in $(seq 1 50); do "$CORE" status --quiet && break; sleep 0.2; done; }
for n in first second; do
  start2; detected; sleep 0.5
  check "$n start: the daemon lives and adds nothing by itself" bash -c 'kill -0 "$0" 2>/dev/null && [ ! -e "$1/settings.json" ]' "$CORE_PID" "$FIDENNE_CONFIG_DIR"
  alive; [ $n = first ] && stop_core
done
"$CORE" pair > "$WORK/pair2.out" 2>&1 & PP=$!
pair_wait "$WORK/pair2.out" $PP && "$CLIENT" --state "$WORK/owner2.json" pair "$LAN_IP" "$PORT" "$PAIR_CODE" --core-id "$PAIR_CID" >/dev/null 2>&1
kill $PP 2>/dev/null; wait $PP 2>/dev/null
wav "$NAS2/good/b.wav" 6
R=$(call owner2 admin.folders.candidates); check "not a candidate" [ "$(data "['candidates']==[]" <<<"$R")" = True ]
TOP=$(call owner2 admin.folders.browse)
check "browse lists it and the link to it, not addable; a plain folder beside them is" \
  [ "$(jq_ "sorted((x['label'].isascii(), x['addable']) for x in d['data']['dirs'])==[(False,False),(True,False),(True,True)]" <<<"$TOP")" = True ]
BAD=$(jq_ "[x['dir_id'] for x in d['data']['dirs'] if not x['label'].isascii()][0]" <<<"$TOP")
for id in "$BAD" "$(child plain-link <<<"$TOP")"; do
  R=$(call owner2 admin.folders.add "{\"dir_id\":\"$id\"}"); check "add over the network: unsupported" [ "$(res <<<"$R")" = "refused:unsupported" ]
  check "the daemon lives" alive
done
for p in "$NAS2/$BADN" "$NAS2/plain-link"; do
  R=$("$CORE" folders add "$p" 2>&1); E=$?; echo "   exit $E: $R" | tr -cd '\11\12\40-\176'
  check "add from the shell: exit 1 and a reason" bash -c '[ "$0" = 1 ] && grep -q "unsupported - .*UTF-8" <<<"$1"' "$E" "$R"
done
R=$(call owner2 admin.folders.add "{\"dir_id\":\"$(child good <<<"$TOP")\"}"); check "the plain folder can still be added" [ "$(res <<<"$R")" = "ok:" ]
check "its track is indexed" wait_tracks owner2 1
alive && ok "the daemon lives" || bad "the daemon lives"
stop_core

echo
echo "RESULT: $PASS passed, $FAIL failed"
[ $FAIL = 0 ]
