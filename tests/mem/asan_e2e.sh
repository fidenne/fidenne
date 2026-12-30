#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# ASan + UBSan + LSan over the full e2e (coreplan PLAN 6.2 / 6.4 "LSan: 0 leaks in e2e"). Linux.
#
# Usage: tests/mem/asan_e2e.sh [--build DIR] [--work DIR] [--out FILE] [--jobs N]
#   --build  an existing sanitizer build; without it one is configured in <work>/build-asan
#            (-fsanitize=address,undefined, FIDENNE_TEST_HOOKS off: the hook build raises SIGSEGV
#            on purpose, which ASan would report). The scan worker is replaced by a plain build
#            (its own sandbox limits cannot host ASan; see below).
# Needs: root (run_e2e.sh adds test addresses to lo), ffmpeg, python3, gcc or clang, the build
# packages from README. Writes <work>/mem-asan.json (gate.py result: mem.lsan_leaks,
# mem.asan_errors) and <work>/san/* report files. Exit code = gate.py's.
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); SRC=$(cd "$HERE/../.." && pwd)
BUILD="" WORK=/tmp/fidenne-mem-asan OUT="" JOBS=""
while [ $# -gt 0 ]; do
  case $1 in
    --build) BUILD=$2; shift 2;;
    --work) WORK=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    --jobs) JOBS=$2; shift 2;;
    *) echo "unknown option $1"; exit 64;;
  esac
done
[ "$(id -u)" = 0 ] || { echo "run as root (run_e2e.sh adds addresses to lo)"; exit 77; }
mkdir -p "$WORK"; rm -rf "$WORK/san"; mkdir -p "$WORK/san"
OUT=${OUT:-$WORK/mem-asan.json}
if [ -z "$BUILD" ]; then
  BUILD="$WORK/build-asan"
  SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined"
  cmake -S "$SRC" -B "$BUILD" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFIDENNE_TEST_HOOKS=OFF \
    -DCMAKE_C_FLAGS="$SAN" -DCMAKE_CXX_FLAGS="$SAN" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" \
    > "$WORK/configure.log" 2>&1 || { tail -20 "$WORK/configure.log"; exit 2; }
  cmake --build "$BUILD" -j"${JOBS:-$(nproc)}" > "$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; exit 2; }
fi
BUILD=$(cd "$BUILD" && pwd)
# The scan worker sandboxes itself (RLIMIT_AS 1 GiB, RLIMIT_FSIZE 0). ASan needs terabytes of
# virtual shadow memory and writes its report files, so an instrumented worker fails every probe
# and every track reads "corrupt". Pair the sanitized daemon and client with a plain worker; the
# worker's parsers are covered by the fuzz targets (ASan/UBSan) instead.
PLAIN="$WORK/build-plain-worker"
cmake -S "$SRC" -B "$PLAIN" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFIDENNE_TEST_HOOKS=OFF -DFIDENNE_BUILD_TESTS=OFF \
  > "$WORK/configure-worker.log" 2>&1 \
  && cmake --build "$PLAIN" --target fidenne-scan-worker -j"${JOBS:-$(nproc)}" > "$WORK/build-worker.log" 2>&1 \
  || { tail -30 "$WORK/build-worker.log"; exit 2; }
cp "$PLAIN/fidenne-scan-worker" "$BUILD/fidenne-scan-worker"
# _FORTIFY_SOURCE stays on from CMakeLists; ASan copes. Each process writes its own report file.
export ASAN_OPTIONS="detect_leaks=1:halt_on_error=0:log_path=$WORK/san/asan:detect_stack_use_after_return=1"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:log_path=$WORK/san/ubsan"
export LSAN_OPTIONS="suppressions=$HERE/lsan.supp:print_suppressions=0"
[ -f "$HERE/lsan.supp" ] || unset LSAN_OPTIONS
"$SRC/tests/e2e/run_e2e.sh" "$BUILD" "$WORK/e2e" > "$WORK/e2e.log" 2>&1
E2E_RC=$?
python3 - "$WORK" "$OUT" "$E2E_RC" <<'PY'
import glob, json, os, platform, re, sys
work, out, rc = sys.argv[1], sys.argv[2], int(sys.argv[3])
leaks = asan = ubsan = 0
files = []
for p in sorted(glob.glob(os.path.join(work, 'san', '*'))):
    t = open(p, errors='replace').read()
    nl = len(re.findall(r'^(?:Direct|Indirect) leak of', t, re.M))
    na = len(re.findall(r'ERROR: AddressSanitizer', t))
    nu = len(re.findall(r'runtime error:', t))
    if nl or na or nu:
        files.append({'file': os.path.basename(p), 'leaks': nl, 'asan': na, 'ubsan': nu})
    leaks += nl; asan += na; ubsan += nu
log = open(os.path.join(work, 'e2e.log'), errors='replace').read()
npass, nfail = len(re.findall(r'^PASS ', log, re.M)), len(re.findall(r'^FAIL ', log, re.M))
m, nm = {'mem.lsan_leaks': leaks, 'mem.asan_errors': asan + ubsan, 'mem.asan_e2e_failures': nfail}, {}
if npass == 0:   # the e2e never ran: no report files is not a clean result
    m = {k: None for k in m}
    nm = {k: f'e2e did not run (exit {rc}, 0 checks); see e2e.log' for k in m}
json.dump({'kind': 'mem_asan', 'host': {'os': platform.system(), 'arch': platform.machine()},
           'e2e': {'exit': rc, 'pass': npass, 'fail': nfail}, 'reports': files[:50],
           'scope': 'daemon, CLI, client and unit tests instrumented; scan worker uninstrumented',
           'metrics': m, 'not_measured': nm}, open(out, 'w'), indent=1)
print(f"e2e exit {rc}: {npass} pass, {nfail} fail; LSan leak records {leaks}, ASan errors {asan}, UBSan {ubsan}")
sys.exit(3 if npass == 0 else 0)
PY
[ $? = 0 ] || { echo "the e2e did not run under the sanitizer build"; exit 2; }
python3 "$SRC/tests/perf/gate.py" --only mem.lsan,mem.asan "$OUT" | tee "$WORK/gate.md"
exit "${PIPESTATUS[0]}"
