#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Starts a throw-away daemon and compares the unauthenticated protocol transcript with the golden file.
# Needs root (adds a test address to lo). Usage: tests/e2e/transcript.sh <build-dir> [--write]
set -uo pipefail
BUILD=$(cd "${1:?usage: transcript.sh <build-dir> [--write]}" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
LAN_IP=${FIDENNE_E2E_LAN_IP:-10.77.0.2}; PORT=${FIDENNE_E2E_PORT:-19420}
WORK=$(mktemp -d /tmp/fidenne-transcript.XXXXXX); mkdir -p "$WORK/config" "$WORK/music"
export FIDENNE_CONFIG_DIR="$WORK/config"
trap 'kill $PID 2>/dev/null; wait $PID 2>/dev/null; rm -rf "$WORK"' EXIT
ip addr add "$LAN_IP/32" dev lo 2>/dev/null || true
FIDENNE_MUSIC_ROOTS="$WORK/music" FIDENNE_SERVE_ENABLED=true FIDENNE_PORT=$PORT "$BUILD/fidenne-cored" >"$WORK/cored.log" 2>&1 & PID=$!
READY=0
for _ in $(seq 1 50); do "$BUILD/fidenne-core" status --quiet && { READY=1; break; }; sleep 0.2; done
[ $READY = 1 ] || { echo "transcript: daemon not ready after 10 s (port $PORT)" >&2; tail -20 "$WORK/cored.log" >&2; exit 1; }
if [ "${2:-}" = --write ]; then
  python3 "$HERE/transcript.py" "$LAN_IP" "$PORT" > "$HERE/transcript.golden"; wc -l "$HERE/transcript.golden"
else
  python3 "$HERE/transcript.py" "$LAN_IP" "$PORT" --check "$HERE/transcript.golden"
fi
