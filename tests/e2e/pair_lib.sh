#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Shared by run_e2e.sh and docker_e2e.sh (sourced, not run).
#
# `fidenne-core pair` prints "Pairing code:" and "Core ID:" with printf into a pipe or file, i.e. block
# buffered, and flushes once at the end; the QR block before them can be larger than the stdio buffer, so
# the two lines can reach the file at different times (and a line can be cut in the middle). Reading
# "Core ID" right after "Pairing code" appeared gave an empty or truncated id and a cascade of
# core_id_mismatch failures (FRICTION #11). pair_wait polls until BOTH values are present and well formed.
#
# pair_wait <pair-output-file> [pair-pid] [timeout-sec]
#   sets PAIR_CODE and PAIR_CID; returns 1 (message on stderr) if they are not complete in time, or if the
#   pair process (when given) exited without printing them.
pair_wait() {
  local f=$1 pid=${2:-} tmo=${3:-${FIDENNE_E2E_PAIR_WAIT_SEC:-20}} i dead=0
  PAIR_CODE=""; PAIR_CID=""
  for ((i = 0; i < tmo * 20; i++)); do
    PAIR_CODE=$(awk '/^Pairing code:/ {print $3; exit}' "$f" 2>/dev/null)
    PAIR_CID=$(awk '/^Core ID:/ {print $3; exit}' "$f" 2>/dev/null)
    if [[ $PAIR_CODE =~ ^[A-Za-z0-9]{4}(-[A-Za-z0-9]{4}){2}$ && $PAIR_CID =~ ^[0-9a-f]{64}$ ]]; then return 0; fi
    # The pair process is gone: look once more at what it left, then stop waiting.
    if [ -n "$pid" ] && ! kill -0 "$pid" 2>/dev/null; then [ $dead = 1 ] && break; dead=1; fi
    sleep 0.05
  done
  echo "pair_wait: no complete 'Pairing code' + 'Core ID' in $f within ${tmo}s (code='$PAIR_CODE' core_id='$PAIR_CID'); output:" >&2
  sed 's/^/   | /' "$f" 2>/dev/null | tail -12 >&2
  PAIR_CODE=""; PAIR_CID=""
  return 1
}
