#!/usr/bin/env bash
# Reproducible release build of the FIDENNE Core server binaries (FR-SEC-06).
#
# Builds the committed source twice, from two different directories, and
# fails unless both builds give byte-identical binaries. Then writes:
#   dist/fidenne-core-<version>-linux-<arch>.tar.gz   fidenne-cored, fidenne-scan-worker, fidenne-core + notices
#   dist/SHA256SUMS                                   checksums of everything in dist/
#   dist/fidenne-core-<version>.spdx.json             SBOM (SPDX 2.3, tools/release/sbom.py)
#   dist/BUILDINFO                                    commit, SOURCE_DATE_EPOCH, compiler and package versions
#
# Anyone with the same Ubuntu release and package versions (listed in BUILDINFO)
# can rebuild the tag and compare SHA256SUMS. tools/release/verify.sh does that.
#
# Usage: tools/release/repro-build.sh [--ref <git-ref>] [--out <dir>] [--jobs N] [--keep]
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
REF=HEAD OUT="$REPO/dist" JOBS=$(nproc) KEEP=0
while [ $# -gt 0 ]; do
  case $1 in
    --ref) REF=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    --jobs) JOBS=$2; shift 2;;
    --keep) KEEP=1; shift;;
    *) echo "unknown option $1" >&2; exit 64;;
  esac
done

COMMIT=$(git -C "$REPO" rev-parse --verify "$REF^{commit}")
export SOURCE_DATE_EPOCH=$(git -C "$REPO" log -1 --format=%ct "$COMMIT")
export TZ=UTC LC_ALL=C LANG=C
umask 022
VERSION=$(git -C "$REPO" show "$COMMIT:CMakeLists.txt" | sed -n 's/^project([^)]*VERSION \([0-9.]*\).*/\1/p' | head -1)
[ -n "$VERSION" ] || VERSION=0.0.0
ARCH=$(dpkg --print-architecture 2>/dev/null || uname -m)
BINS="fidenne-cored fidenne-scan-worker fidenne-core"
SCRATCH=$(mktemp -d /tmp/fidenne-repro.XXXXXX)
[ "$KEEP" = 1 ] || trap 'rm -rf "$SCRATCH"' EXIT

build_once() {   # $1 = source dir (differs between the two builds on purpose)
  local src=$1 bld=$1-build
  mkdir -p "$src"
  git -C "$REPO" archive "$COMMIT" | tar -x -C "$src"
  # Path-independent output: map the source and build dirs to fixed names,
  # no build path in debug info or __FILE__, deterministic archives.
  local map="-ffile-prefix-map=$src=/usr/src/fidenne-core -ffile-prefix-map=$bld=/usr/src/fidenne-core/build"
  cmake -S "$src" -B "$bld" -G "Unix Makefiles" \
    -DCMAKE_BUILD_TYPE=Release -DFIDENNE_BUILD_TESTS=OFF -DFIDENNE_TEST_HOOKS=OFF \
    -DCMAKE_C_FLAGS="$map" -DCMAKE_CXX_FLAGS="$map" \
    -DCMAKE_EXE_LINKER_FLAGS="-Wl,--build-id=sha1" \
    -DCMAKE_AR=/usr/bin/ar -DCMAKE_C_ARCHIVE_CREATE="<CMAKE_AR> qcD <TARGET> <LINK_FLAGS> <OBJECTS>" \
    -DCMAKE_CXX_ARCHIVE_CREATE="<CMAKE_AR> qcD <TARGET> <LINK_FLAGS> <OBJECTS>" \
    -DCMAKE_C_ARCHIVE_FINISH="<CMAKE_RANLIB> -D <TARGET>" -DCMAKE_CXX_ARCHIVE_FINISH="<CMAKE_RANLIB> -D <TARGET>" \
    > "$bld.cmake.log" 2>&1
  cmake --build "$bld" -j "$JOBS" --target $BINS > "$bld.build.log" 2>&1 || { tail -30 "$bld.build.log" >&2; return 1; }
}

echo "== commit $COMMIT, version $VERSION, SOURCE_DATE_EPOCH=$SOURCE_DATE_EPOCH, $ARCH"
build_once "$SCRATCH/a/src"
build_once "$SCRATCH/b/a-longer/other-name"
A=$SCRATCH/a/src-build B=$SCRATCH/b/a-longer/other-name-build
same=1
for b in $BINS; do
  ha=$(sha256sum "$A/$b" | cut -c1-64); hb=$(sha256sum "$B/$b" | cut -c1-64)
  if [ "$ha" = "$hb" ]; then echo "   same  $ha  $b"; else echo "   DIFF  $ha / $hb  $b"; same=0; fi
done
if [ "$same" != 1 ]; then
  echo "builds differ; scratch kept in $SCRATCH" >&2
  trap - EXIT
  command -v diffoscope >/dev/null && echo "compare with: diffoscope $A/<bin> $B/<bin>" >&2
  exit 1
fi
for b in $BINS; do
  grep -q -a -- "$SCRATCH" "$A/$b" && { echo "build path leaked into $b" >&2; exit 1; }
done

echo "== packaging"
mkdir -p "$OUT"
NAME=fidenne-core-$VERSION-linux-$ARCH
STAGE=$SCRATCH/stage/$NAME
mkdir -p "$STAGE/bin" "$STAGE/share/doc/LICENSES"
for b in $BINS; do install -m 0755 "$A/$b" "$STAGE/bin/$b"; done
for f in LICENSE NOTICE LICENSING.md CONTRIBUTING.md THIRD_PARTY_NOTICES.md \
         LICENSES/Apache-2.0.txt LICENSES/GPL-3.0-only.txt; do
  git -C "$REPO" show "$COMMIT:$f" > "$STAGE/share/doc/$f"
  test -s "$STAGE/share/doc/$f"
done
cmp "$STAGE/share/doc/LICENSE" "$STAGE/share/doc/LICENSES/GPL-3.0-only.txt"
if git -C "$REPO" cat-file -e "$COMMIT:packaging/systemd/fidenne-cored.service" 2>/dev/null; then
  mkdir -p "$STAGE/share/systemd"
  for f in fidenne-cored.service fidenne-core.env; do git -C "$REPO" show "$COMMIT:packaging/systemd/$f" > "$STAGE/share/systemd/$f"; done
fi
find "$STAGE" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
tar --sort=name --mtime="@$SOURCE_DATE_EPOCH" --owner=0 --group=0 --numeric-owner \
    --pax-option=exthdr.name=%d/PaxHeaders/%f,delete=atime,delete=ctime \
    -C "$SCRATCH/stage" -cf - "$NAME" | gzip -9 -n > "$OUT/$NAME.tar.gz"

{
  echo "commit=$COMMIT"
  echo "version=$VERSION"
  echo "source_date_epoch=$SOURCE_DATE_EPOCH"
  echo "arch=$ARCH"
  echo "os=$(. /etc/os-release; echo "$ID $VERSION_ID")"
  echo "cc=$(cc --version | head -1)"
  echo "cxx=$(c++ --version | head -1)"
  echo "cmake=$(cmake --version | head -1)"
  echo "ld=$(ld --version | head -1)"
  for b in $BINS; do echo "sha256 $b $(sha256sum "$A/$b" | cut -c1-64)"; done
  echo "# runtime and build packages (dpkg name=version)"
  "$REPO/tools/release/sbom.py" --list-packages "$A/fidenne-cored" "$A/fidenne-scan-worker" "$A/fidenne-core"
} > "$OUT/BUILDINFO"
"$REPO/tools/release/sbom.py" --repo "$SCRATCH/a/src" --commit "$COMMIT" --version "$VERSION" \
  --tarball "$OUT/$NAME.tar.gz" "$A/fidenne-cored" "$A/fidenne-scan-worker" "$A/fidenne-core" \
  > "$OUT/fidenne-core-$VERSION.spdx.json"
touch -d "@$SOURCE_DATE_EPOCH" "$OUT/BUILDINFO" "$OUT/fidenne-core-$VERSION.spdx.json"
(cd "$OUT" && sha256sum "$NAME.tar.gz" BUILDINFO "fidenne-core-$VERSION.spdx.json" > SHA256SUMS)
echo "== done: $OUT"
cat "$OUT/SHA256SUMS"
