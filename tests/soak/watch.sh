#!/bin/sh
# Watch an already-running Fidenne Core for days (AC-08 on the real NAS).
#
# Unlike soak.sh this adds no load and starts nothing: it only samples the
# daemon you already run (Docker container or systemd service) while people
# use it normally, and writes samples.csv + events.log in the format that
# tests/soak/analyze.py reads. POSIX sh, no python needed on the NAS.
#
# Run as root (to read another user's /proc/<pid>/fd), e.g. over SSH:
#   sudo sh watch.sh --docker fidenne-core --config /volume1/docker/fidenne-core/config \
#                    --work /volume1/docker/fidenne-soak --days 7
#   sudo sh watch.sh --systemd --config /var/lib/fidenne-core --work /var/tmp/fidenne-soak --days 7
# Keep it running after you log out:  nohup sudo sh watch.sh ... >/dev/null 2>&1 &
# Then, on any machine with python3:  python3 tests/soak/analyze.py <work-dir>
# Stop early: touch <work-dir>/stop
set -u
MODE= CONTAINER= CFG= WORK= DAYS=7 SAMPLE=60 DUSER=
while [ $# -gt 0 ]; do
  case $1 in
    --docker)     MODE=docker; CONTAINER=$2; shift 2;;
    --systemd)    MODE=systemd; shift;;
    --config)     CFG=$2; shift 2;;
    --work)       WORK=$2; shift 2;;
    --days)       DAYS=$2; shift 2;;
    --sample-sec) SAMPLE=$2; shift 2;;
    --exec-user)  DUSER=$2; shift 2;;   # docker exec -u, default: the container's PUID:PGID
    *) echo "unknown option $1" >&2; exit 64;;
  esac
done
[ -n "$MODE" ] && [ -n "$CFG" ] && [ -n "$WORK" ] || { sed -n '2,16p' "$0"; exit 64; }
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 77; }
case "$DAYS$SAMPLE" in *[!0-9.]*) echo "--days and --sample-sec must be numbers" >&2; exit 64;; esac

if [ "$MODE" = docker ] && [ -z "$DUSER" ]; then
  env_of() { docker inspect -f '{{range .Config.Env}}{{println .}}{{end}}' "$CONTAINER" | sed -n "s/^$1=//p" | tail -n 1; }
  DUSER="$(env_of PUID):$(env_of PGID)"
  [ "$DUSER" = ":" ] && DUSER=1000:1000
fi

find_pid() {
  if [ "$MODE" = docker ]; then
    p=$(docker inspect -f '{{.State.Pid}}' "$CONTAINER" 2>/dev/null)
    [ "${p:-0}" != 0 ] && echo "$p"
  else
    systemctl show -p MainPID --value fidenne-cored 2>/dev/null | grep -v '^0$'
  fi
}
status_json() {
  if [ "$MODE" = docker ]; then
    docker exec -u "$DUSER" "$CONTAINER" fidenne-core status --json 2>/dev/null
  else
    runuser -u fidenne -- env FIDENNE_CONFIG_DIR="$CFG" fidenne-core status --json 2>/dev/null
  fi
}
num() { grep -o "\"$1\": *[0-9]*" | head -n 1 | grep -o '[0-9]*$'; }
kb() { [ -f "$1" ] && du -k "$1" | cut -f1; }

mkdir -p "$WORK"; rm -f "$WORK/stop"
EVENTS="$WORK/events.log"; SAMPLES="$WORK/samples.csv"
ev() { echo "$(date +%s) $*" >> "$EVENTS"; }
echo "t_sec,pid,rss_kb,fds,threads,worker_restarts,sessions,streams,library_db_kb,auth_db_kb,wal_kb" > "$SAMPLES"
: > "$EVENTS"
T0=$(date +%s)
END=$(awk -v t="$T0" -v d="$DAYS" 'BEGIN { printf "%d", t + d * 86400 }')
ev "start mode=$MODE days=$DAYS sample=$SAMPLE"
LAST=
while [ ! -f "$WORK/stop" ] && [ "$(date +%s)" -lt "$END" ]; do
  p=$(find_pid)
  t=$(( $(date +%s) - T0 ))
  if [ -n "$p" ] && [ -d "/proc/$p" ]; then
    [ -n "$LAST" ] && [ "$p" != "$LAST" ] && ev "daemon_gone pid $LAST -> $p (restarted)"
    LAST=$p
    rss=$(awk '/^VmRSS:/{print $2}' "/proc/$p/status")
    thr=$(awk '/^Threads:/{print $2}' "/proc/$p/status")
    fds=$(ls "/proc/$p/fd" 2>/dev/null | wc -l | tr -d ' ')
    js=$(status_json)
    if [ -n "$js" ]; then
      st="$(echo "$js" | num worker_restarts),$(echo "$js" | num sessions),$(echo "$js" | num streams)"
      ev "status_ok"
    else
      st=",,"; ev "status_fail"
    fi
    echo "$t,$p,$rss,$fds,$thr,$st,$(kb "$CFG/library.db"),$(kb "$CFG/auth.db"),$(kb "$CFG/library.db-wal")" >> "$SAMPLES"
  else
    ev "daemon_gone"
    echo "$t,${LAST:-0},,,,,,,,," >> "$SAMPLES"
  fi
  sleep "$SAMPLE"
done
ev "end"
echo "done: python3 tests/soak/analyze.py $WORK"
