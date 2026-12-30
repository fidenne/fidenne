#!/usr/bin/env bash
# Runs the image with host networking, pairs from the host and streams.
# Usage: tests/e2e/docker_e2e.sh <host-build-dir> <music-dir> [image]
set -uo pipefail
BUILD=$(cd "${1:?build dir}" && pwd); MUSIC=$(cd "${2:?music dir}" && pwd); IMAGE=${3:-fidenne-core:0.1.0}
HERE=$(cd "$(dirname "$0")" && pwd); . "$HERE/pair_lib.sh"
# Parallel runs share the host network: give each its own FIDENNE_E2E_PORT and FIDENNE_E2E_LAN_IP.
# The container name and work dir follow the port when it is not the default.
LAN_IP=${FIDENNE_E2E_LAN_IP:-10.77.0.2}; PORT=${FIDENNE_E2E_PORT:-19420}
SUF=${FIDENNE_E2E_PORT:+-$FIDENNE_E2E_PORT}; CNAME=fidenne-core-e2e$SUF
# Missing ip or ss used to pass silently (no test address, vacuous wildcard check).
for c in docker ip ss python3 sha256sum; do command -v "$c" >/dev/null || { echo "docker_e2e: needs $c (ip/ss: iproute2)" >&2; exit 2; }; done
[ -x "$BUILD/fidenne-core-client" ] || { echo "docker_e2e: $BUILD/fidenne-core-client not found" >&2; exit 2; }
WORK=/tmp/fidenne-docker-e2e$SUF; rm -rf "$WORK"; mkdir -p "$WORK/config"
PASS=0; FAIL=0
check(){ local n=$1; shift; if "$@"; then PASS=$((PASS+1)); echo "PASS  $n"; else FAIL=$((FAIL+1)); echo "FAIL  $n"; fi; }
jq_(){ python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
H0=$(cd "$MUSIC" && find . -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum | cut -c1-64)
ip addr add "$LAN_IP/32" dev lo 2>/dev/null || ip -o addr show dev lo | grep -q " $LAN_IP/" || { echo "docker_e2e: could not add $LAN_IP to lo (run as root)" >&2; exit 2; }
docker rm -f "$CNAME" >/dev/null 2>&1
run(){ docker run -d --name "$CNAME" --network host --read-only --tmpfs /tmp \
  --cap-drop ALL --cap-add CHOWN --cap-add SETUID --cap-add SETGID --cap-add DAC_OVERRIDE --security-opt no-new-privileges \
  -e PUID=1000 -e PGID=1000 -e FIDENNE_SERVE_ENABLED=true -e FIDENNE_PORT="$PORT" \
  -v "$WORK/config:/config" -v "$MUSIC:/music:ro" "$IMAGE" >/dev/null; }
wait_healthy(){ for _ in $(seq 1 60); do [ "$(docker inspect -f '{{.State.Health.Status}}' "$CNAME")" = healthy ] && return 0; sleep 1; done; return 1; }
X="docker exec -u 1000:1000 $CNAME fidenne-core"
run; check "container healthy (HEALTHCHECK = fidenne-core status --quiet)" wait_healthy
docker exec "$CNAME" ps -o user,pid,comm -e | sed 's/^/   /'
check "daemon and worker run as uid 1000" bash -c "! docker exec $CNAME ps -o uid=,comm= -e | grep -E 'fidenne' | grep -qvE '^ *1000 '"
check "/config owned by 1000:1000" [ "$(stat -c %u:%g "$WORK/config/auth.db")" = "1000:1000" ]
$X status | sed 's/^/   /'
ss -tlnH "sport = :$PORT" | awk '{print "   listen " $4}'
check "no wildcard listener from the container" bash -c "! ss -tlnH 'sport = :$PORT' | awk '{print \$4}' | grep -qE '^(0\\.0\\.0\\.0|\\[::\\]|\\*):'"
$X pair > "$WORK/pair.out" 2>&1 & PP=$!
# Wait for BOTH lines to be complete (FRICTION #11: "Core ID" used to be read before it was written).
if pair_wait "$WORK/pair.out" $PP; then
  R=$("$BUILD/fidenne-core-client" --state "$WORK/dev.json" pair "$LAN_IP" $PORT "$PAIR_CODE" --core-id "$PAIR_CID")
else
  R='{"error":"harness_pair_output_incomplete"}'
fi
kill $PP 2>/dev/null; wait $PP 2>/dev/null; echo "   $R"
check "paired from the host" grep -q '"paired":true' <<<"$R"
for _ in $(seq 1 50); do [ "$($X status --json | jq_ "d['scanner']['scanning']")" = False ] && break; sleep 0.2; done
TID=$("$BUILD/fidenne-core-client" --state "$WORK/dev.json" call library.search '{"q":"Sine One"}' | jq_ "d['data']['tracks'][0]['track_id']")
R=$("$BUILD/fidenne-core-client" --state "$WORK/dev.json" fetch "$TID" original "$WORK/o.flac")
check "original stream from container matches file sha256" [ "$(jq_ "d['sha256']" <<<"$R")" = "$(sha256sum "$MUSIC/Album A/01 Sine One.flac" | cut -c1-64)" ]
R=$("$BUILD/fidenne-core-client" --state "$WORK/dev.json" fetch "$TID" opus-128 "$WORK/o.opus")
check "opus-128 from container decodes to $(jq_ "d['opus']['seconds']" <<<"$R") s" grep -q '"seconds":12.0' <<<"$R"
docker kill -s KILL "$CNAME" >/dev/null; docker start "$CNAME" >/dev/null
check "healthy again after SIGKILL + restart" wait_healthy
R=$("$BUILD/fidenne-core-client" --state "$WORK/dev.json" info)
check "pairing kept across restart" grep -q '"result":"ok"' <<<"$R"
check "library.db ok after SIGKILL ($($X status --json | jq_ "d['db']['library']"))" [ "$($X status --json | jq_ "d['db']['library']")" = ok ]
docker logs "$CNAME" 2>&1 | tail -4 | sed 's/^/   log: /'
docker rm -f "$CNAME" >/dev/null
H1=$(cd "$MUSIC" && find . -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum | cut -c1-64)
check "music folder unchanged" [ "$H0" = "$H1" ]
echo; echo "image: $IMAGE ($(docker image inspect -f '{{.Os}}/{{.Architecture}}' "$IMAGE"))"; echo "RESULT: $PASS passed, $FAIL failed"; [ $FAIL -eq 0 ]
