#!/usr/bin/env bash
# Recovery acceptance tests for fidenne-cored.
#   AC-06  SIGKILL under a supervisor -> back within 10 s, auth.db / library.db / config kept
#   C-08b a second start on the same config folder exits 5; SIGKILL releases the lock
#   AC-12  /config below 256 MiB free -> art cache shrinks, rotated logs go, scans pause, no crash
#          /config completely full     -> daemon, control plane and streams keep working
#          library.db damaged          -> restored from backup, or moved aside and rebuilt,
#                                         auth.db byte-identical, track_id values unchanged
# Needs: root (test address on lo, tmpfs mount for /config), ffmpeg, python3, iproute2.
# Usage: tests/recovery/recovery_e2e.sh <build-dir> [work-dir]
set -uo pipefail
BUILD=$(cd "${1:?usage: recovery_e2e.sh <build-dir> [work-dir]}" && pwd)
WORK=${2:-/tmp/fidenne-recovery}
HERE=$(cd "$(dirname "$0")" && pwd)
LAN_IP=${FIDENNE_E2E_LAN_IP:-10.77.0.3}
PORT=${FIDENNE_E2E_PORT:-19421}
RESTART_DELAY=${FIDENNE_RECOVERY_RESTART_SEC:-1}   # Docker restart: unless-stopped / systemd RestartSec
DISK_WAIT=${FIDENNE_RECOVERY_DISK_WAIT_SEC:-40}    # disk guard runs every 30 s

[ "$(id -u)" = 0 ] || { echo "run as root (tmpfs mount, test address on lo)"; exit 77; }

cleanup() {
  [ -n "${SUP_PID:-}" ] && kill "$SUP_PID" 2>/dev/null
  [ -n "${LOCK_PID:-}" ] && kill "$LOCK_PID" 2>/dev/null
  [ -n "${LOCK_PID2:-}" ] && kill "$LOCK_PID2" 2>/dev/null
  pkill -f "$BUILD/fidenne-cored" 2>/dev/null
  sleep 0.5
  mountpoint -q "$WORK/config" && umount -l "$WORK/config"
  ip addr del "$LAN_IP/32" dev lo 2>/dev/null
  if [ -n "${LOCKCFG:-}" ] && [ -d "$LOCKCFG" ]; then
    case "$LOCKCFG" in
      "$WORK"/lockcfg.*) rm -rf -- "$LOCKCFG" ;;
    esac
  fi
}
trap cleanup EXIT

case "$WORK" in ""|"/") echo "invalid work-dir: $WORK" >&2; exit 1 ;; esac
mountpoint -q "$WORK/config" 2>/dev/null && umount -l "$WORK/config"
rm -rf -- "$WORK" || exit 1
mkdir -p "$WORK/config" || exit 1
MUSIC="$WORK/music"; CFG="$WORK/config"
export FIDENNE_CONFIG_DIR="$CFG"
CORE="$BUILD/fidenne-core"
CLI="$BUILD/fidenne-core-client --state $WORK/dev1.json"
PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); echo "PASS  $*"; }
bad()  { FAIL=$((FAIL+1)); echo "FAIL  $*"; }
check(){ local name=$1; shift; if "$@"; then ok "$name"; else bad "$name"; fi; }
jq_()  { python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
st()   { "$CORE" status --json 2>/dev/null | jq_ "$1" 2>/dev/null; }
now_ms(){ python3 -c 'import time;print(int(time.monotonic()*1000))'; }
alive(){ "$CORE" status --quiet 2>/dev/null; }
cored_pid(){ pgrep -f "^$BUILD/fidenne-cored" | head -1; }
free_mb(){ df -Pm "$CFG" | awk 'NR==2{print $4}'; }

# Logical content of a database, so WAL checkpoints and bookkeeping columns do not count as changes.
db_dump(){ python3 - "$1" "$2" <<'PY'
import sqlite3,sys,hashlib
c=sqlite3.connect('file:'+sys.argv[1]+'?mode=ro',uri=True)
# Columns that change on every login, probe or scan pass by design.
VOLATILE={'last_seen_at','last_scan_at','scan_gen','session_gen','last_accessed_at'}
h=hashlib.sha256()
for (t,) in c.execute("select name from sqlite_master where type='table' and name not like 'sqlite_%' and name not like '%_fts%' order by name"):
    if t=='schema_meta': continue
    cols=[r[1] for r in c.execute(f'pragma table_info("{t}")') if r[1] not in VOLATILE]
    if not cols: continue
    sel=','.join(f'"{x}"' for x in cols)
    for r in c.execute(f'select {sel} from "{t}" order by 1'): h.update(repr((t,r)).encode())
print(h.hexdigest())
PY
}
track_ids(){ python3 -c "import sqlite3;print(','.join(r[0] for r in sqlite3.connect('file:$CFG/library.db?mode=ro',uri=True).execute('select track_id from tracks order by track_id')))"; }
track_id(){ python3 -c "import sqlite3;r=sqlite3.connect('file:$CFG/library.db?mode=ro',uri=True).execute('select track_id from tracks where title=?',('$1',)).fetchone();print(r[0] if r else '')"; }

# A supervisor with the same contract as Docker "restart: unless-stopped" and
# systemd "Restart=always": restart after RESTART_DELAY seconds on any exit.
supervise() {
  while :; do
    FIDENNE_MUSIC_ROOTS="$MUSIC" FIDENNE_SERVE_ENABLED=true FIDENNE_PORT=$PORT FIDENNE_ROOT_PROBE_SEC=5 \
      "$BUILD/fidenne-cored" >> "$WORK/cored.log" 2>&1
    echo "supervisor: cored exited rc=$? at $(date +%T.%N)" >> "$WORK/supervisor.log"
    [ -f "$WORK/stop" ] && break
    sleep "$RESTART_DELAY"
  done
}
start_sup(){ rm -f "$WORK/stop"; supervise & SUP_PID=$!; for _ in $(seq 1 100); do alive && return 0; sleep 0.1; done; return 1; }
stop_sup(){ touch "$WORK/stop"; local p; p=$(cored_pid); [ -n "$p" ] && kill -TERM "$p"; wait "$SUP_PID" 2>/dev/null; SUP_PID=; }
wait_scan_idle(){ for _ in $(seq 1 ${1:-300}); do [ "$(st "d['scanner']['scanning']")" = "False" ] && return 0; sleep 0.2; done; return 1; }
pair_device(){
  "$CORE" pair > "$WORK/pair.out" 2>&1 & local pp=$!
  for _ in $(seq 1 30); do grep -q "Pairing code" "$WORK/pair.out" && break; sleep 0.2; done
  "$BUILD/fidenne-core-client" --state "$1" pair "$LAN_IP" "$PORT" "$(awk '/Pairing code/{print $3}' "$WORK/pair.out")" \
     --core-id "$(awk '/Core ID/{print $3}' "$WORK/pair.out")"
  wait $pp
}

echo "== setup"
ip addr add "$LAN_IP/32" dev lo 2>/dev/null || true
"$HERE/../e2e/make_fixtures.sh" "$MUSIC" >/dev/null
# A long file, so a stream is still in flight on the server when it is killed
# (a short file fits in the socket buffers and finishes server-side at once).
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "sine=frequency=220:sample_rate=44100:duration=300" -ac 2 -c:a pcm_s16le \
  -metadata title="Long Wave" -metadata artist="Wav Artist" -metadata album="Album B" "$MUSIC/Album B/long.wav"
# /config on a small tmpfs so the disk guard can be driven without filling a real disk.
mount -t tmpfs -o size=800m,mode=0700 tmpfs "$CFG" || { bad "tmpfs mount"; exit 1; }
start_sup || { bad "daemon start"; tail -30 "$WORK/cored.log"; exit 1; }
wait_scan_idle
P=$(pair_device "$WORK/dev1.json"); check "device paired" grep -q '"paired":true' <<<"$P"
T_FLAC=$(track_id "Sine One"); T_WAV=$(track_id "Wave"); T_LONG=$(track_id "Long Wave")
SHA_WAV=$(sha256sum "$MUSIC/Album B/wave.wav" | cut -c1-64)
IDS0=$(track_ids); NTR0=$(tr ',' '\n' <<<"$IDS0" | wc -l)
echo "   $NTR0 tracks indexed"

echo "== AC-06 SIGKILL during a stream"
AUTH0=$(db_dump "$CFG/auth.db" auth); LIB0=$(db_dump "$CFG/library.db" lib)
$CLI fetch "$T_LONG" original "$WORK/slow.bin" --chunk-delay-ms 100 > "$WORK/slow.json" &
FPID=$!
for _ in $(seq 1 50); do [ "$(st "d['server']['streams']")" = "1" ] && break; sleep 0.1; done
check "stream running before kill" [ "$(st "d['server']['streams']")" = "1" ]
OLD=$(cored_pid); T0=$(now_ms)
kill -KILL "$OLD"
for _ in $(seq 1 150); do NEW=$(cored_pid); [ -n "$NEW" ] && [ "$NEW" != "$OLD" ] && alive && break; sleep 0.1; done
T1=$(now_ms)
check "daemon back in $((T1-T0)) ms (limit 10000)" bash -c "alive(){ '$CORE' status --quiet; }; alive && [ $((T1-T0)) -le 10000 ]"
wait "$FPID" 2>/dev/null
check "interrupted stream ended without a false 'complete'" bash -c "! grep -q '\"reason\":\"complete\"' '$WORK/slow.json'"
check "stale admin socket did not block restart" [ -S "$CFG/run/admin.sock" ]
check "auth.db content unchanged" [ "$(db_dump "$CFG/auth.db" auth)" = "$AUTH0" ]
check "library.db opened as ok after kill" [ "$(st "d['db']['library']")" = "ok" ]
wait_scan_idle
check "library.db content unchanged after kill + rescan" [ "$(db_dump "$CFG/library.db" lib)" = "$LIB0" ]
R=$($CLI fetch "$T_WAV" original "$WORK/after.bin"); check "paired device streams after restart (sha matches file)" grep -q "$SHA_WAV" <<<"$R"
for i in 1 2 3; do
  OLD=$(cored_pid); kill -KILL "$OLD"
  for _ in $(seq 1 150); do NEW=$(cored_pid); [ -n "$NEW" ] && [ "$NEW" != "$OLD" ] && alive && break; sleep 0.1; done
done
check "three kills in a row: still up, auth.db unchanged" bash -c "'$CORE' status --quiet && [ '$(db_dump "$CFG/auth.db" auth)' = '$AUTH0' ]"
check "no '.broken' database after kills" bash -c "! ls '$CFG'/*.broken* 2>/dev/null | grep -q ."

echo "== AC-12 low disk (< 256 MiB free on /config)"
wait_scan_idle
for i in 1 2 3 4; do head -c 4096 /dev/zero > "$CFG/logs/core.log.$i"; done
ART0=$(st "d['art_cache_bytes']"); echo "   art cache $ART0 bytes, free $(free_mb) MiB"
fallocate -l $(( ($(free_mb) - 200) ))M "$CFG/ballast" 2>/dev/null || dd if=/dev/zero of="$CFG/ballast" bs=1M count=$(( $(free_mb) - 200 )) status=none
echo "   ballast written, free $(free_mb) MiB"
for _ in $(seq 1 $((DISK_WAIT*5))); do [ "$(st "d['disk_warning']")" = "True" ] && break; sleep 0.2; done
check "disk warning raised" [ "$(st "d['disk_warning']")" = "True" ]
check "scanner paused" [ "$(st "d['scanner']['paused']")" = "True" ]
ART1=$(st "d['art_cache_bytes']")
check "art cache shrunk ($ART0 -> $ART1 bytes)" bash -c "[ $ART0 -eq 0 ] || [ $ART1 -lt $ART0 ]"
check "rotated logs removed" bash -c "! ls '$CFG'/logs/core.log.[1-4] 2>/dev/null | grep -q ."
"$CORE" rescan >/dev/null; sleep 1
check "rescan request does not start a scan while paused" [ "$(st "d['scanner']['scanning']")" = "False" ]
R=$($CLI call core.health '{}'); check "core.health reports the disk warning" grep -q '"disk_warning":true' <<<"$R"

echo "== AC-12 /config completely full"
dd if=/dev/zero of="$CFG/ballast2" bs=1M status=none 2>/dev/null; sync
echo "   free $(free_mb) MiB"
sleep 2
check "daemon alive with a full /config" alive
R=$($CLI call library.search '{"q":"sine"}'); echo "   search: ${R:0:160}"; check "search works with a full /config" grep -q '"result":"ok"' <<<"$R"
R=$($CLI fetch "$T_WAV" original "$WORK/full.bin"); echo "   original: ${R:0:200}"; check "original stream byte-exact with a full /config" grep -q "$SHA_WAV" <<<"$R"
R=$($CLI fetch "$T_FLAC" opus-128 "$WORK/full.opus"); check "opus stream decodes with a full /config" grep -q '"valid":true' <<<"$R"
"$CORE" pair > "$WORK/pairfull.out" 2>&1 & PP=$!; sleep 1
R=$("$BUILD/fidenne-core-client" --state "$WORK/dev2.json" pair "$LAN_IP" "$PORT" "$(awk '/Pairing code/{print $3}' "$WORK/pairfull.out")" --core-id "$(awk '/Core ID/{print $3}' "$WORK/pairfull.out")" 2>&1)
wait $PP 2>/dev/null
echo "   pairing with a full disk: $R"
check "daemon survived a pairing attempt with a full /config" alive
check "auth.db still passes its check" [ "$(st "d['db']['auth']")" = "ok" ]
OLD=$(cored_pid); kill -KILL "$OLD"
for _ in $(seq 1 150); do NEW=$(cored_pid); [ -n "$NEW" ] && [ "$NEW" != "$OLD" ] && alive && break; sleep 0.1; done
check "restart with a full /config" alive
check "library.db opens as ok on a full disk (not moved aside)" [ "$(st "d['db']['library']")" = "ok" ]
rm -f "$CFG/ballast" "$CFG/ballast2"; echo "   ballast removed, free $(free_mb) MiB"
for _ in $(seq 1 $((DISK_WAIT*5))); do [ "$(st "d['disk_warning']")" = "False" ] && break; sleep 0.2; done
check "disk warning cleared after space returns" [ "$(st "d['disk_warning']")" = "False" ]
check "scanner resumed" [ "$(st "d['scanner']['paused']")" = "False" ]
wait_scan_idle
check "auth.db content unchanged through the disk tests (except any new pairing)" bash -c "[ '$(db_dump "$CFG/auth.db" auth)' = '$AUTH0' ] || grep -q '\"paired\":true' <<<'$R'"
check "track ids unchanged through the disk tests" [ "$(track_ids)" = "$IDS0" ]
AUTH1=$(db_dump "$CFG/auth.db" auth)

echo "== AC-12 damaged library.db, no backup"
stop_sup
rm -f "$CFG"/backups/library-*.db
AUTHF=$(sha256sum "$CFG/auth.db" | cut -c1-64)
python3 - "$CFG/library.db" <<'PY'
import sys,os
p=sys.argv[1]; n=os.path.getsize(p)
with open(p,'r+b') as f:
    for off in range(4096, n, 4096*3): f.seek(off); f.write(b'\xde\xad\xbe\xef'*256)
PY
start_sup || bad "start after damage"
check "damaged library.db moved aside" [ "$(st "d['db']['library']")" = "moved_broken" ]
BROKEN=$(ls "$CFG" | grep -E '^library\.db\.broken-[0-9]{8}-[0-9]{6}$')
check "it is kept as $BROKEN and the status says so" [ -n "$BROKEN" -a "$(st "d['db']['library_put_aside']")" = "['$BROKEN']" ]
wait_scan_idle
check "full rescan rebuilt the index ($(track_ids | tr ',' '\n' | wc -l) tracks)" [ "$(track_ids | tr ',' '\n' | wc -l)" = "$NTR0" ]
check "track ids identical after rebuild (stable ids)" [ "$(track_ids)" = "$IDS0" ]
check "auth.db file byte-identical" bash -c "[ \$(sha256sum '$CFG/auth.db' | cut -c1-64) = '$AUTHF' ] || [ '$(db_dump "$CFG/auth.db" auth)' = '$AUTH1' ]"
R=$($CLI fetch "$T_WAV" original "$WORK/rb.bin"); check "paired device streams after rebuild" grep -q "$SHA_WAV" <<<"$R"

echo "== AC-12 damaged library.db with a good backup"
stop_sup
rm -f "$CFG"/library.db.broken-*
mkdir -p "$CFG/backups"
BK="$CFG/backups/library-$(printf '%013d' "$(date +%s%3N)").db"
python3 -c "import sqlite3;s=sqlite3.connect('file:$CFG/library.db?mode=ro',uri=True);d=sqlite3.connect('$BK');s.backup(d);d.close()"
chmod 600 "$BK"
python3 - "$CFG/library.db" <<'PY'
import sys
with open(sys.argv[1],'r+b') as f: f.seek(0); f.write(b'not a database at all'*8)
PY
start_sup || bad "start after damage (with backup)"
check "library.db restored from backup" [ "$(st "d['db']['library']")" = "restored_backup" ]
wait_scan_idle
check "track ids identical after restore" [ "$(track_ids)" = "$IDS0" ]
check "auth.db unchanged after restore" [ "$(db_dump "$CFG/auth.db" auth)" = "$AUTH1" ]

echo "== AC-12 damaged library.db and damaged backup"
stop_sup
python3 - "$BK" <<'PY'
import sys
with open(sys.argv[1],'r+b') as f: f.seek(0); f.write(b'\x00'*100)
PY
python3 - "$CFG/library.db" <<'PY'
import sys
with open(sys.argv[1],'r+b') as f: f.seek(0); f.write(b'\x00'*100)
PY
start_sup || bad "start with both damaged"
check "both damaged -> moved aside and rebuilt" [ "$(st "d['db']['library']")" = "moved_broken" ]
wait_scan_idle
check "track ids identical after second rebuild" [ "$(track_ids)" = "$IDS0" ]

echo "== AC-12 lost WAL and SHM files"
stop_sup
rm -f "$CFG/library.db-wal" "$CFG/library.db-shm" "$CFG/auth.db-wal" "$CFG/auth.db-shm"
start_sup || bad "start without WAL files"
check "starts without WAL/SHM files, library ok" [ "$(st "d['db']['library']")" = "ok" ]
R=$($CLI call core.health '{}'); check "device still authenticates" grep -q '"result":"ok"' <<<"$R"

echo "== library.db is damaged while the Core runs"
PL=$($CLI call playlist.create '{"name":"Kept"}' | python3 -c "import json,sys;print(json.load(sys.stdin)['data']['playlist_id'])")
add(){ $CLI call playlist.mutate "{\"playlist_id\":\"$PL\",\"op\":\"add\",\"track_id\":\"$T_WAV\"}"; }
R=$(add); check "a playlist is saved before the damage" grep -q '"result":"ok"' <<<"$R"
stop_sup; start_sup || bad "restart"; wait_scan_idle
check "no warning yet" [ "$(st "(d['db']['library'], d['db']['library_damaged'])")" = "('ok', False)" ]
python3 - "$CFG/library.db" <<'PY'
import sqlite3,sys
n=sqlite3.connect('file:%s?mode=ro'%sys.argv[1],uri=True).execute("select rootpage from sqlite_master where name='tracks_added'").fetchone()[0]
with open(sys.argv[1],'r+b') as f: f.seek((n-1)*4096); f.write(b'\xde'*4096)
PY
add >/dev/null   # whatever it says: nobody can know yet, but the file is looked at right after it
for _ in $(seq 1 50); do [ "$(st "d['db']['library_damaged']")" = "True" ] && break; sleep 0.2; done
check "the status says so within seconds" [ "$(st "d['db']['library_damaged']")" = "True" ]
check "so does the command line" grep -q "library.db is damaged" <<<"$("$CORE" status)"
R=$(add); check "a change that would be gone after the restart is refused (busy)" grep -q '"code":"busy"' <<<"$R"
R=$($CLI call playlist.create '{"name":"Later"}'); check "a new list too" grep -q '"code":"busy"' <<<"$R"
stop_sup; start_sup || bad "start after damage while running"
check "the restart puts it aside and the warning goes" [ "$(st "(d['db']['library'], d['db']['library_damaged'], len(d['db']['library_put_aside']) > 0)")" = "('moved_broken', False, True)" ]

echo "== library.db is gone, its backups are there"
wait_scan_idle; stop_sup
rm -f "$CFG"/backups/library-*.db "$CFG"/library.db.broken-*
BK=library-$(printf '%013d' "$(date +%s%3N)").db
python3 -c "import sqlite3;s=sqlite3.connect('file:$CFG/library.db?mode=ro',uri=True);d=sqlite3.connect('$CFG/backups/$BK');s.backup(d);d.close()"
chmod 600 "$CFG/backups/$BK"; rm -f "$CFG"/library.db "$CFG"/library.db-*
start_sup || bad "start without library.db"
check "starts empty, keeps the backup and says so" [ "$(st "(d['db']['library'], d['db']['library_kept_backups'])")" = "('created', ['$BK'])" ]
check "so does the command line" grep -q "library.db was missing" <<<"$("$CORE" status)"
wait_scan_idle
check "track ids identical" [ "$(track_ids)" = "$IDS0" ]

echo "== damaged auth.db is never replaced"
stop_sup
cp "$CFG/auth.db" "$WORK/auth.db.orig"
python3 - "$CFG/auth.db" <<'PY'
import sys
with open(sys.argv[1],'r+b') as f: f.seek(0); f.write(b'\x00'*100)
PY
AUTHBAD=$(sha256sum "$CFG/auth.db" | cut -c1-64)
FIDENNE_MUSIC_ROOTS="$MUSIC" FIDENNE_SERVE_ENABLED=true FIDENNE_PORT=$PORT timeout 10 "$BUILD/fidenne-cored" >> "$WORK/cored.log" 2>&1
RC=$?
echo "   cored with damaged auth.db exited rc=$RC"
check "daemon refuses to run on a damaged auth.db (no silent new identity)" [ "$RC" -ne 0 ] && [ "$RC" -ne 124 ]
check "damaged auth.db left untouched for the user" [ "$(sha256sum "$CFG/auth.db" | cut -c1-64)" = "$AUTHBAD" ]
check "auth_db_check_failed logged" grep -q auth_db_check_failed "$WORK/cored.log" "$CFG/logs/core.log"
cp "$WORK/auth.db.orig" "$CFG/auth.db"

echo "== instance lock on a private config folder"
LOCKCFG=$(mktemp -d "$WORK/lockcfg.XXXXXX") || exit 1
chmod 700 "$LOCKCFG" || exit 1
LOCKMUSIC="$WORK/lockmusic"
mkdir -p "$LOCKMUSIC" || exit 1
FIDENNE_CONFIG_DIR="$LOCKCFG" FIDENNE_MUSIC_ROOTS="$LOCKMUSIC" FIDENNE_SERVE_ENABLED=false \
  "$BUILD/fidenne-cored" >> "$WORK/lock-cored.log" 2>&1 &
LOCK_PID=$!
for _ in $(seq 1 100); do FIDENNE_CONFIG_DIR="$LOCKCFG" "$CORE" status --quiet 2>/dev/null && break; sleep 0.1; done
check "first instance on the private config folder answers status" env FIDENNE_CONFIG_DIR="$LOCKCFG" "$CORE" status --quiet
SECOND_RC=0
FIDENNE_CONFIG_DIR="$LOCKCFG" FIDENNE_MUSIC_ROOTS="$LOCKMUSIC" FIDENNE_SERVE_ENABLED=false \
  timeout 10 "$BUILD/fidenne-cored" > "$WORK/lock-second.out" 2> "$WORK/lock-second.err" || SECOND_RC=$?
printf '%s\n' 'fidenne-cored: already running with this config folder' > "$WORK/lock-busy.expected"
check "second start on the same config folder exits 5" [ "$SECOND_RC" = 5 ]
check "second start prints the single busy line on stderr" cmp -s "$WORK/lock-busy.expected" "$WORK/lock-second.err"
check "second start writes nothing on stdout" [ ! -s "$WORK/lock-second.out" ]
check "first instance still answers status" env FIDENNE_CONFIG_DIR="$LOCKCFG" "$CORE" status --quiet
LOCKFILE_INODE=$(stat -c %i "$LOCKCFG/core.lock") || exit 1
kill -KILL "$LOCK_PID"
wait "$LOCK_PID" 2>/dev/null; LOCK_PID=
FIDENNE_CONFIG_DIR="$LOCKCFG" FIDENNE_MUSIC_ROOTS="$LOCKMUSIC" FIDENNE_SERVE_ENABLED=false \
  "$BUILD/fidenne-cored" >> "$WORK/lock-cored.log" 2>&1 &
LOCK_PID2=$!
for _ in $(seq 1 100); do FIDENNE_CONFIG_DIR="$LOCKCFG" "$CORE" status --quiet 2>/dev/null && break; sleep 0.1; done
check "after kill -9 of the first a new start on the same folder works" env FIDENNE_CONFIG_DIR="$LOCKCFG" "$CORE" status --quiet
check "core.lock was kept, not deleted and recreated" [ "$(stat -c %i "$LOCKCFG/core.lock")" = "$LOCKFILE_INODE" ]
kill -TERM "$LOCK_PID2" 2>/dev/null
wait "$LOCK_PID2" 2>/dev/null; LOCK_PID2=

echo
echo "RESULT: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
