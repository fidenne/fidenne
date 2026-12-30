#!/usr/bin/env bash
# Builds a reproducible Debian package from a release archive made by
# tools/release/repro-build.sh.
#
# Usage: packaging/deb/build-deb.sh <fidenne-core-<version>-linux-<arch>.tar.gz> <out>
#
# <out> is either a .deb path or a directory (the default file name is
# fidenne-core_<version>_<arch>.deb). The binaries are installed without any
# Linux capabilities.
set -euo pipefail
export TZ=UTC LC_ALL=C LANG=C
umask 022

TAR=${1:?usage: build-deb.sh <dist tar.gz> <out>}
OUT=${2:?usage: build-deb.sh <dist tar.gz> <out>}
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
SBOM="$REPO/tools/release/sbom.py"

die() { echo "build-deb: $*" >&2; exit 1; }
[ -f "$TAR" ] || die "no such archive: $TAR"
[ -f "$SBOM" ] || die "missing $SBOM"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/fidenne-deb.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

TOP=$(tar -tzf "$TAR" | sed 's#^\./##' | awk -F/ 'NF { print $1; exit }')
case "$TOP" in
  fidenne-core-*-linux-amd64) ARCH=amd64 ;;
  fidenne-core-*-linux-arm64) ARCH=arm64 ;;
  *) die "unexpected archive root: $TOP" ;;
esac
REST=${TOP#fidenne-core-}
VERSION=${REST%-linux-$ARCH}
[ -n "$VERSION" ] || die "cannot read the version from $TOP"

tar -xzf "$TAR" -C "$WORK"
SRC="$WORK/$TOP"
[ -d "$SRC" ] || die "archive has no $TOP directory"
for b in fidenne-cored fidenne-scan-worker fidenne-core; do
  [ -f "$SRC/bin/$b" ] || die "archive is missing bin/$b"
done

if [ -z "${SOURCE_DATE_EPOCH:-}" ]; then
  SOURCE_DATE_EPOCH=$(stat -c %Y "$SRC/bin/fidenne-cored")
fi
export SOURCE_DATE_EPOCH

STAGE="$WORK/pkg"
mkdir -p "$STAGE/DEBIAN" "$STAGE/usr/bin" "$STAGE/lib/systemd/system" \
         "$STAGE/etc/fidenne-core" "$STAGE/usr/share/doc/fidenne-core"
for b in fidenne-cored fidenne-scan-worker fidenne-core; do
  install -m 0755 "$SRC/bin/$b" "$STAGE/usr/bin/$b"
done

# systemd unit: binaries live in /usr/bin in the package.
UNIT="$SRC/share/systemd/fidenne-cored.service"
[ -f "$UNIT" ] || UNIT="$REPO/packaging/systemd/fidenne-cored.service"
sed 's#/usr/local/bin/#/usr/bin/#g' "$UNIT" > "$STAGE/lib/systemd/system/fidenne-cored.service"
chmod 0644 "$STAGE/lib/systemd/system/fidenne-cored.service"

# Conffile: every line commented out, so the service starts with its defaults.
ENVFILE="$SRC/share/systemd/fidenne-core.env"
[ -f "$ENVFILE" ] || ENVFILE="$REPO/packaging/systemd/fidenne-core.env"
awk '{ if ($0 ~ /^[[:space:]]*$/ || $0 ~ /^[[:space:]]*#/) print; else print "# " $0 }' "$ENVFILE" \
  > "$STAGE/etc/fidenne-core/fidenne-core.env"
chmod 0644 "$STAGE/etc/fidenne-core/fidenne-core.env"
printf '%s\n' /etc/fidenne-core/fidenne-core.env > "$STAGE/DEBIAN/conffiles"
chmod 0644 "$STAGE/DEBIAN/conffiles"

# Keep the notices from this binary archive, never substitute checkout files.
doc="$STAGE/usr/share/doc/fidenne-core"
mkdir -p "$doc/LICENSES"
for f in LICENSE NOTICE LICENSING.md CONTRIBUTING.md THIRD_PARTY_NOTICES.md \
         LICENSES/Apache-2.0.txt LICENSES/GPL-3.0-only.txt; do
  test -s "$SRC/share/doc/$f"
  install -m 0644 "$SRC/share/doc/$f" "$doc/$f"
done
cmp "$doc/LICENSE" "$doc/LICENSES/GPL-3.0-only.txt"
cat "$doc/NOTICE" "$doc/LICENSE" "$doc/LICENSES/Apache-2.0.txt" "$doc/THIRD_PARTY_NOTICES.md" > "$doc/copyright"
chmod 0644 "$doc/copyright"

# Runtime packages from the SBOM tool: pkg=version, without the "(build)" lines.
PKGS=$(python3 "$SBOM" --list-packages \
         "$STAGE/usr/bin/fidenne-cored" "$STAGE/usr/bin/fidenne-scan-worker" "$STAGE/usr/bin/fidenne-core" \
  | awk -F= 'NF >= 2 && $2 !~ /[[:space:]]*\(build\)[[:space:]]*$/ {
               p=$1; v=$2
               sub(/^[[:space:]]+/, "", p); sub(/[[:space:]]+$/, "", p); sub(/[[:space:]]+$/, "", v)
               if (p != "" && v != "") print p " (>= " v ")"
             }' \
  | sort -u | paste -sd, - | sed 's/,/, /g')
DEPENDS="adduser"
[ -z "$PKGS" ] || DEPENDS="$DEPENDS, $PKGS"

cat > "$STAGE/DEBIAN/control" <<EOF
Package: fidenne-core
Version: $VERSION
Architecture: $ARCH
Maintainer: FIDENNE <fidenne@example.invalid>
Section: sound
Priority: optional
Depends: $DEPENDS
Description: FIDENNE Core music streaming server
 Headless music server for Fidenne apps on the LAN and over Tailscale.
EOF
chmod 0644 "$STAGE/DEBIAN/control"

cat > "$STAGE/DEBIAN/postinst" <<'SCRIPT'
#!/bin/sh
set -e
if [ "$1" = "configure" ]; then
  if ! id fidenne >/dev/null 2>&1; then
    adduser --system --group --home /var/lib/fidenne-core --no-create-home --shell /usr/sbin/nologin fidenne
  fi
  if [ -d /run/systemd/system ]; then
    systemctl daemon-reload
    systemctl enable --now fidenne-cored.service
  fi
  echo "FIDENNE Core is installed. The claim code is printed in the service log:"
  echo "  journalctl -u fidenne-cored"
fi
exit 0
SCRIPT

cat > "$STAGE/DEBIAN/prerm" <<'SCRIPT'
#!/bin/sh
set -e
if [ "$1" = "remove" ] && [ -d /run/systemd/system ]; then
  systemctl stop fidenne-cored.service || true
fi
exit 0
SCRIPT

cat > "$STAGE/DEBIAN/postrm" <<'SCRIPT'
#!/bin/sh
set -e
if [ "$1" = "purge" ]; then
  rm -rf /var/lib/fidenne-core
  if id fidenne >/dev/null 2>&1; then
    deluser --system fidenne >/dev/null 2>&1 || userdel fidenne >/dev/null 2>&1 || true
  fi
  if getent group fidenne >/dev/null 2>&1; then
    delgroup --system fidenne >/dev/null 2>&1 || groupdel fidenne >/dev/null 2>&1 || true
  fi
fi
exit 0
SCRIPT
chmod 0755 "$STAGE/DEBIAN/postinst" "$STAGE/DEBIAN/prerm" "$STAGE/DEBIAN/postrm"

find "$STAGE" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +

case "$OUT" in
  */) mkdir -p "$OUT"; DEB="${OUT%/}/fidenne-core_${VERSION}_${ARCH}.deb" ;;
  *.deb) mkdir -p "$(dirname "$OUT")"; DEB="$OUT" ;;
  *)
    if [ -d "$OUT" ]; then
      DEB="$OUT/fidenne-core_${VERSION}_${ARCH}.deb"
    else
      mkdir -p "$OUT"
      DEB="$OUT/fidenne-core_${VERSION}_${ARCH}.deb"
    fi
    ;;
esac

dpkg-deb --root-owner-group --build "$STAGE" "$DEB"
echo "$DEB"
