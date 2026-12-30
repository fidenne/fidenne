#!/usr/bin/env bash
# C-02 daemon-level check: with no FIDENNE_MUSIC_ROOTS the daemon finds the music folder by itself,
# keeps it in settings.json, scans it, never writes into it and does not log folder names;
# a restart keeps the root; FIDENNE_MUSIC_ROOTS takes over and locks.
# Needs a build with -DFIDENNE_TEST_HOOKS=ON (FIDENNE_TEST_DETECT_BASES), python3.
# Usage: tests/roots/roots_daemon.sh <build-dir> [work-dir]
set -uo pipefail
BUILD=$(cd "${1:?usage: roots_daemon.sh <build-dir> [work-dir]}" && pwd)
WORK=${2:-/tmp/fidenne-roots-daemon}
rm -rf "$WORK"; mkdir -p "$WORK/config" "$WORK/nas/volume1" "$WORK/nas/volume1/Photo/2024"
PASS=0; FAIL=0
check(){ local name=$1; shift; if "$@"; then PASS=$((PASS+1)); echo "PASS  $name"; else FAIL=$((FAIL+1)); echo "FAIL  $name"; fi; }
grep -q FIDENNE_TEST_DETECT_BASES "$BUILD/fidenne-cored" || { echo "needs a FIDENNE_TEST_HOOKS build"; exit 2; }

python3 - "$WORK/nas" <<'PY'
import os, struct, sys, wave
nas = sys.argv[1]
def wav(path, n):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with wave.open(path, 'wb') as w:
        w.setnchannels(2); w.setsampwidth(2); w.setframerate(44100)
        w.writeframes(b''.join(struct.pack('<hh', (i * 37) % 3000, (i * 11) % 3000) for i in range(2205 + n)))
for i in range(5):
    wav(f"{nas}/volume1/Secret Name Music/Artist X/Album {i % 2}/track{i}.wav", i)
wav(f"{nas}/volume1/Secret Name Music/@eaDir/thumb.wav", 9)
wav(f"{nas}/volume1/#recycle/old.wav", 10)
open(f"{nas}/volume1/Photo/2024/a.jpg", 'wb').write(b'x')
PY
MUSIC="$WORK/nas/volume1/Secret Name Music"
tree_hash(){ (cd "$WORK/nas" && find . -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum | cut -c1-64); }
H0=$(tree_hash)
tracks(){ python3 - "$WORK/config/library.db" <<'PY'
import sqlite3, sys
try:
    c = sqlite3.connect('file:' + sys.argv[1] + '?mode=ro', uri=True)
    print(c.execute("select count(*) from tracks where status='online'").fetchone()[0])
except Exception:
    print(-1)
PY
}
wait_tracks(){ for _ in $(seq 1 100); do [ "$(tracks)" = "$1" ] && return 0; sleep 0.2; done; return 1; }
start(){ ( env "$@" FIDENNE_CONFIG_DIR="$WORK/config" FIDENNE_LOG_STDERR=false FIDENNE_SERVE_ENABLED=false "$BUILD/fidenne-cored" >> "$WORK/cored.out" 2>&1 & echo $! > "$WORK/pid" ); PID=$(cat "$WORK/pid"); }
# Ended, also when nobody has collected it: the daemon is no child of this shell, and process 1 of a container may be a program
# that does not do it (timeout, for example). kill -0 says yes to such a rest for ever.
ended(){ ! kill -0 "$PID" 2>/dev/null || grep -q '^State:[[:space:]]*Z' "/proc/$PID/status" 2>/dev/null; }
stop(){ kill -TERM "$PID" 2>/dev/null; for _ in $(seq 1 50); do ended && return 0; sleep 0.2; done; kill -KILL "$PID" 2>/dev/null; return 1; }
LOG="$WORK/config/logs/core.log"
SET="$WORK/config/settings.json"

# 1) first run, nothing configured
start FIDENNE_TEST_DETECT_BASES="$WORK/nas"
check "auto-detected folder is indexed (5 tracks; @eaDir and #recycle ignored)" wait_tracks 5
check "settings.json records the root as auto" grep -q '"origin": "auto"' "$SET"
check "settings.json is 0600" [ "$(stat -c %a "$SET")" = 600 ]
check "log: detect_done and root_added" bash -c "grep -q ' detect_done ' '$LOG' && grep -q ' root_added ' '$LOG'"
check "log: no folder name or path" bash -c "! grep -q -e 'Secret' -e 'volume1' -e 'Artist X' '$LOG'"
stop; check "daemon stops cleanly" [ $? = 0 ]
check "music tree untouched (AC-01 read-only hash)" [ "$(tree_hash)" = "$H0" ]

# 2) restart: the root comes from settings.json (detection finds nothing new to add)
rm -f "$WORK/config/library.db" "$WORK/config/library.db-wal" "$WORK/config/library.db-shm"
start FIDENNE_TEST_DETECT_BASES="$WORK/none"
check "restart re-indexes the persisted root without detection" wait_tracks 5
check "restart did not add another root" [ "$(grep -c '"path"' "$SET")" = 1 ]
stop

# 3) FIDENNE_MUSIC_ROOTS wins and locks; settings.json stays as it was
cp "$SET" "$WORK/settings.before"
mkdir -p "$WORK/envroot"; cp "$MUSIC/Artist X/Album 0/track0.wav" "$WORK/envroot/one.wav"
rm -f "$WORK/config/library.db" "$WORK/config/library.db-wal" "$WORK/config/library.db-shm"
start FIDENNE_MUSIC_ROOTS="$WORK/envroot" FIDENNE_TEST_DETECT_BASES="$WORK/nas"
check "env root indexed (1 track), settings root ignored" wait_tracks 1
check "log: roots_locked 1" grep -q 'roots_locked=1' "$LOG"
check "no detection while locked" bash -c "[ \$(grep -c ' detect_done ' '$LOG') = 2 ]"
stop
check "settings.json unchanged while locked" cmp -s "$SET" "$WORK/settings.before"
check "music tree untouched at the end" [ "$(tree_hash)" = "$H0" ]
echo "roots_daemon: $PASS passed, $FAIL failed"
[ "$FAIL" = 0 ]
