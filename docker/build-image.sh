#!/usr/bin/env bash
# Builds the FIDENNE Core image for one platform (linux/amd64 or linux/arm64).
#
#   docker/build-image.sh                                  # host platform, base from Docker Hub
#   docker/build-image.sh --platform linux/arm64           # NAS image (QEMU on an x86 host)
#   docker/build-image.sh --platform linux/arm64 --base ubuntu-base
#
# --base hub          FROM ubuntu:24.04 on Docker Hub (default).
# --base ubuntu-base  Canonical's own Ubuntu Base 24.04 tarball from cdimage.ubuntu.com,
#                     checked against SHA256SUMS and its Ubuntu archive signature, then
#                     imported as a local image. Same Ubuntu release, no Docker Hub pull,
#                     so it also works when Docker Hub's anonymous pull limit is hit.
#
# Cross builds need QEMU binfmt on the host (Debian/Ubuntu: apt install qemu-user-static).
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/.." && pwd)
VERSION=$(sed -nE 's/^project\(fidenne_core VERSION ([0-9.]+).*/\1/p' "$ROOT/CMakeLists.txt")
case "$(uname -m)" in x86_64|amd64) HOST=linux/amd64 ;; aarch64|arm64) HOST=linux/arm64 ;; *) HOST=unknown ;; esac
PLATFORM=$HOST; BASE=hub; TAG=""; EXTRA=()
UBUNTU_SERIES=24.04
CDIMAGE=https://cdimage.ubuntu.com/ubuntu-base/releases/$UBUNTU_SERIES/release
KEYRING=${UBUNTU_KEYRING:-/usr/share/keyrings/ubuntu-archive-keyring.gpg}
CACHE=${XDG_CACHE_HOME:-$HOME/.cache}/fidenne-core/ubuntu-base

usage(){ sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }
die(){ echo "build-image: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
  case "$1" in
    --platform) PLATFORM=${2:?}; shift 2 ;;
    --base)     BASE=${2:?}; shift 2 ;;
    --tag)      TAG=${2:?}; shift 2 ;;
    --build-arg) EXTRA+=(--build-arg "${2:?}"); shift 2 ;;
    -h|--help)  usage 0 ;;
    *) echo "unknown option: $1" >&2; usage 1 ;;
  esac
done

case "$PLATFORM" in linux/amd64) ARCH=amd64 ;; linux/arm64) ARCH=arm64 ;; *) die "platform must be linux/amd64 or linux/arm64" ;; esac
[ -n "$TAG" ] || TAG="fidenne-core:$VERSION-$ARCH"

if [ "$PLATFORM" != "$HOST" ] && [ "$ARCH" = arm64 ] && [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]; then
  die "building $PLATFORM on $HOST needs QEMU binfmt (Debian/Ubuntu: apt install qemu-user-static; see README)"
fi

case "$BASE" in
  hub)
    BASE_IMAGE="ubuntu:$UBUNTU_SERIES" ;;
  ubuntu-base)
    command -v gpgv >/dev/null || die "gpgv is needed to check the Ubuntu signature"
    [ -r "$KEYRING" ] || die "Ubuntu archive keyring not found at $KEYRING (apt install ubuntu-keyring, or set UBUNTU_KEYRING)"
    mkdir -p "$CACHE"; cd "$CACHE"
    curl -fsSL -o SHA256SUMS "$CDIMAGE/SHA256SUMS"
    curl -fsSL -o SHA256SUMS.gpg "$CDIMAGE/SHA256SUMS.gpg"
    gpgv --keyring "$KEYRING" SHA256SUMS.gpg SHA256SUMS >/dev/null 2>&1 || die "SHA256SUMS signature check failed"
    FILE=$(grep -oE "ubuntu-base-$UBUNTU_SERIES(\.[0-9]+)?-base-$ARCH\.tar\.gz" SHA256SUMS | sort -V | tail -1)
    [ -n "$FILE" ] || die "no Ubuntu Base $UBUNTU_SERIES tarball for $ARCH in SHA256SUMS"
    WANT=$(grep -E " \*?$FILE\$" SHA256SUMS | cut -d' ' -f1)
    if [ ! -f "$FILE" ] || [ "$(sha256sum "$FILE" | cut -d' ' -f1)" != "$WANT" ]; then
      curl -fL -# -o "$FILE.part" "$CDIMAGE/$FILE"; mv "$FILE.part" "$FILE"
    fi
    [ "$(sha256sum "$FILE" | cut -d' ' -f1)" = "$WANT" ] || die "checksum mismatch for $FILE"
    POINT=$(sed -E "s/ubuntu-base-([0-9.]+)-base-.*/\1/" <<<"$FILE")
    BASE_IMAGE="fidenne-base/ubuntu:$POINT-$ARCH"
    docker image inspect "$BASE_IMAGE" >/dev/null 2>&1 || docker import --platform "$PLATFORM" \
      --change 'CMD ["/bin/bash"]' "$FILE" "$BASE_IMAGE" >/dev/null
    echo "base: $FILE (sha256 $WANT, signature ok) -> $BASE_IMAGE"
    cd "$ROOT" ;;
  *) die "--base must be hub or ubuntu-base" ;;
esac

echo "building $TAG for $PLATFORM from $BASE_IMAGE"
docker build --platform "$PLATFORM" --build-arg "BASE_IMAGE=$BASE_IMAGE" "${EXTRA[@]}" \
  -f "$ROOT/docker/Dockerfile" -t "$TAG" "$ROOT"
docker image inspect "$TAG" -f 'built {{index .RepoTags 0}} ({{.Os}}/{{.Architecture}}, {{.Size}} bytes)'
