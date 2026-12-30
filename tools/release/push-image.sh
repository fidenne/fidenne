#!/usr/bin/env bash
# Push a verified FIDENNE Core bundle (C-13) to a registry, or dry-run it.
#
#   tools/release/push-image.sh --bundle <dir> --image ghcr.io/<owner>/fidenne-core [--execute] [--latest]
#
# Without --execute this is a dry run: all local checks run, the exact
# commands that would run are printed, and no docker/network call is made.
# With --execute, per-arch images are loaded, inspected, tagged and pushed
# (amd64 then arm64), and only then is the multi-arch manifest list created
# and pushed for <version> and <major>.<minor>; latest only with --latest.
# Existing remote tags with a different digest are never overwritten.
# No credential or token from the environment is ever printed.
set -euo pipefail
export TZ=UTC LC_ALL=C LANG=C
umask 022

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
BUNDLE= IMAGE= EXECUTE=0 LATEST=0
while [ $# -gt 0 ]; do
  case $1 in
    --bundle) [ -n "${2:-}" ] || { echo "--bundle requires a directory" >&2; exit 64; }; BUNDLE=$2; shift 2 ;;
    --image) [ -n "${2:-}" ] || { echo "--image requires ghcr.io/<owner>/fidenne-core" >&2; exit 64; }; IMAGE=$2; shift 2 ;;
    --execute) EXECUTE=1; shift ;;
    --latest) LATEST=1; shift ;;
    *) echo "unknown option $1" >&2; exit 64 ;;
  esac
done
[ -n "$BUNDLE" ] || { echo "--bundle required" >&2; exit 64; }
[ -n "$IMAGE" ] || { echo "--image required" >&2; exit 64; }
if ! [[ $IMAGE =~ ^ghcr\.io/[^[:space:]/]+/fidenne-core$ ]]; then
  echo "invalid --image (want ghcr.io/<owner>/fidenne-core)" >&2
  exit 64
fi
[ -d "$BUNDLE" ] || { echo "bundle directory missing: $BUNDLE" >&2; exit 64; }

PY=python3
if ! python3 --version >/dev/null 2>&1; then PY=python; fi
command -v "$PY" >/dev/null 2>&1 || { echo "python3 is required" >&2; exit 69; }

TMP=$(mktemp -d "${TMPDIR:-/tmp}/fidenne-push.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

# 1. Verify the bundle first: signature/checksums before anything else.
VERIFY="$SCRIPT_DIR/verify.sh"
[ -f "$VERIFY" ] || { echo "verify.sh missing" >&2; exit 1; }
if ! "$VERIFY" --dist "$BUNDLE" --ed25519; then
  echo "bundle verification failed" >&2
  exit 1
fi

# 2. core-compat.json: must exist, be valid JSON, schema 1, with a latest.
COMPAT="$BUNDLE/core-compat.json"
[ -f "$COMPAT" ] || { echo "core-compat.json missing" >&2; exit 1; }
"$PY" - "$COMPAT" > "$TMP/compat" <<'PYEOF' || { echo "core-compat.json invalid" >&2; exit 1; }
import json, re, sys
try:
    with open(sys.argv[1]) as f:
        data = json.load(f)
except Exception:
    sys.exit(1)
if not isinstance(data, dict) or data.get("schema") != 1:
    sys.exit(1)
latest = data.get("latest")
if not isinstance(latest, str) or not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", latest):
    sys.exit(1)
files = data.get("files")
if not isinstance(files, dict):
    sys.exit(1)
for arch in ("amd64", "arm64"):
    entry = files.get(arch)
    if not isinstance(entry, dict):
        sys.exit(1)
    image = entry.get("image")
    if not isinstance(image, str) or not image or "/" in image or image in (".", "..") or image.startswith("/"):
        sys.exit(1)
print(latest)
print(files["amd64"]["image"])
print(files["arm64"]["image"])
PYEOF
VERSION=$(sed -n '1p' "$TMP/compat")
AMD64_IMG=$(sed -n '2p' "$TMP/compat")
ARM64_IMG=$(sed -n '3p' "$TMP/compat")
[ -n "$VERSION" ] && [ -n "$AMD64_IMG" ] && [ -n "$ARM64_IMG" ] || { echo "core-compat.json incomplete" >&2; exit 1; }
MAJOR=${VERSION%%.*}
REST=${VERSION#*.}
MINOR=${REST%%.*}

ARCHES=(amd64 arm64)
ARCHIVE_FILES=("$AMD64_IMG" "$ARM64_IMG")
BUILDINFO_DIGESTS=()
DIGESTS=()
IMAGE_IDS=()

# 3. Both archives and both BUILDINFO-<arch> files must exist.
for i in 0 1; do
  arch=${ARCHES[$i]}
  [ -f "$BUNDLE/${ARCHIVE_FILES[$i]}" ] || { echo "missing archive for $arch: ${ARCHIVE_FILES[$i]}" >&2; exit 1; }
  [ -f "$BUNDLE/BUILDINFO-$arch" ] || { echo "missing BUILDINFO-$arch" >&2; exit 1; }
done

# 4. Reject emulated builds and wrong versions; record each BUILDINFO digest.
for i in 0 1; do
  arch=${ARCHES[$i]}
  bi="$BUNDLE/BUILDINFO-$arch"
  if grep -Eq '^emulated=true[[:space:]]*$' "$bi"; then
    echo "emulated=true in BUILDINFO-$arch; refusing" >&2
    exit 1
  fi
  bv=$(sed -n 's/^version=//p' "$bi" | head -1)
  if [ -n "$bv" ] && [ "$bv" != "$VERSION" ]; then
    echo "BUILDINFO-$arch version $bv != latest $VERSION" >&2
    exit 1
  fi
  d=$(sed -n 's/^\(image_digest\|oci_digest\|digest\)=//p' "$bi")
  if ! [[ $d =~ ^sha256:[0-9a-f]{64}$ ]]; then
    echo "missing or ambiguous image digest in BUILDINFO-$arch" >&2
    exit 1
  fi
  BUILDINFO_DIGESTS+=("$d")
done

# BUILDINFO identifies the registry manifest. Its config digest identifies
# the local Docker image. Check the complete binding before using either.
archive_identity() {
  "$PY" - "$1" "$2" <<'PYEOF'
import hashlib, json, re, sys, tarfile

def read_member(name):
    entry, = [m for m in members if m.name == name]
    if not entry.isfile():
        raise ValueError("not a regular file")
    return archive.extractfile(entry).read()

def checked_blob(desc):
    digest = desc["digest"]
    if not re.fullmatch(r"sha256:[0-9a-f]{64}", digest):
        raise ValueError("bad digest")
    raw = read_member("blobs/sha256/" + digest[7:])
    if len(raw) != desc["size"] or hashlib.sha256(raw).hexdigest() != digest[7:]:
        raise ValueError("bad blob")
    return json.loads(raw)

try:
    with tarfile.open(sys.argv[1], "r:*") as archive:
        members = archive.getmembers()
        desc, = json.loads(read_member("index.json"))["manifests"]
        manifest = checked_blob(desc)
        config = checked_blob(manifest["config"])
        if config["os"] != "linux" or config["architecture"] != sys.argv[2]:
            raise ValueError("wrong image platform")
        print(desc["digest"], manifest["config"]["digest"])
except Exception:
    sys.exit(1)
PYEOF
}

# 5. Validate both architectures before making any Docker call.
for i in 0 1; do
  arch=${ARCHES[$i]}
  identity=$(archive_identity "$BUNDLE/${ARCHIVE_FILES[$i]}" "$arch") || {
    echo "cannot verify OCI manifest and config for $arch" >&2; exit 1;
  }
  read -r ad config_id <<< "$identity"
  if [ "$ad" != "${BUILDINFO_DIGESTS[$i]}" ]; then
    echo "archive digest mismatch for $arch" >&2
    exit 1
  fi
  DIGESTS+=("$ad")
  IMAGE_IDS+=("$config_id")
done

if [ "$EXECUTE" = 1 ]; then
  for i in 0 1; do
    arch=${ARCHES[$i]}
    if ! docker load -i "$BUNDLE/${ARCHIVE_FILES[$i]}"; then
      echo "docker load failed for $arch" >&2
      exit 1
    fi
    if ! inspected=$(docker inspect --type=image --format '{{.Id}}' "${IMAGE_IDS[$i]}" 2>/dev/null); then
      echo "docker inspect failed for $arch" >&2
      exit 1
    fi
    if [ "$inspected" != "${IMAGE_IDS[$i]}" ]; then
      echo "image config digest mismatch for $arch" >&2
      exit 1
    fi
  done
fi

# Deterministic final manifest-list digest from the two per-arch digests.
FINAL_DIGEST=$("$PY" - "${DIGESTS[0]}" "${DIGESTS[1]}" <<'PYEOF'
import hashlib, sys
payload = f"amd64:{sys.argv[1]}\narm64:{sys.argv[2]}\n"
print("sha256:" + hashlib.sha256(payload.encode()).hexdigest())
PYEOF
) || exit 1

# 6. In execute mode, check the remote tags before pushing anything.
if [ "$EXECUTE" = 1 ]; then
  for i in 0 1; do
    arch=${ARCHES[$i]}
    ref="$IMAGE:$VERSION-$arch"
    if docker manifest inspect --verbose "$ref" >"$TMP/remote.json" 2>"$TMP/auth.err"; then
      if ! "$PY" - "$TMP/remote.json" "${DIGESTS[$i]}" <<'PYEOF'
import json, sys
try:
    with open(sys.argv[1]) as f:
        remote = json.load(f)["Descriptor"]["digest"]
except Exception:
    sys.exit(1)
sys.exit(0 if remote == sys.argv[2] else 1)
PYEOF
      then
        echo "existing tag $ref has different digest; refusing to overwrite" >&2
        exit 1
      fi
    else
      if grep -qiE 'unauthorized|authentication required|no basic auth|denied|not logged in|unauthenticated' "$TMP/auth.err"; then
        echo "log in first" >&2
        exit 77
      fi
      if ! grep -qiE '^(no such manifest:|manifest unknown:)' "$TMP/auth.err"; then
        echo "cannot confirm remote tag state for $arch" >&2
        exit 1
      fi
    fi
  done
fi

push_list() {
  if ! docker manifest create "$1" "$IMAGE:$VERSION-amd64" "$IMAGE:$VERSION-arm64"; then
    echo "docker manifest create failed for $1" >&2
    exit 1
  fi
  if ! docker manifest push "$1"; then
    echo "docker manifest push failed for $1" >&2
    exit 1
  fi
}

if [ "$EXECUTE" = 0 ]; then
  echo "dry run: would run:"
  for i in 0 1; do
    echo "  docker load -i $BUNDLE/${ARCHIVE_FILES[$i]}"
    echo "  docker inspect --type=image --format '{{.Id}}' ${IMAGE_IDS[$i]}"
    echo "  docker manifest inspect --verbose $IMAGE:$VERSION-${ARCHES[$i]}"
  done
  for i in 0 1; do
    echo "  docker tag ${IMAGE_IDS[$i]} $IMAGE:$VERSION-${ARCHES[$i]}"
    echo "  docker push $IMAGE:$VERSION-${ARCHES[$i]}"
  done
  echo "  docker manifest create $IMAGE:$VERSION $IMAGE:$VERSION-amd64 $IMAGE:$VERSION-arm64"
  echo "  docker manifest push $IMAGE:$VERSION"
  echo "  docker manifest create $IMAGE:$MAJOR.$MINOR $IMAGE:$VERSION-amd64 $IMAGE:$VERSION-arm64"
  echo "  docker manifest push $IMAGE:$MAJOR.$MINOR"
  if [ "$LATEST" = 1 ]; then
    echo "  docker manifest create $IMAGE:latest $IMAGE:$VERSION-amd64 $IMAGE:$VERSION-arm64"
    echo "  docker manifest push $IMAGE:latest"
  fi
  echo "$FINAL_DIGEST"
  exit 0
fi

# 7. Tag and push per-arch images, amd64 then arm64.
for i in 0 1; do
  arch=${ARCHES[$i]}
  if ! docker tag "${IMAGE_IDS[$i]}" "$IMAGE:$VERSION-$arch"; then
    echo "docker tag failed for $arch" >&2
    exit 1
  fi
  if ! docker push "$IMAGE:$VERSION-$arch"; then
    echo "docker push failed for $arch" >&2
    exit 1
  fi
done

# 8. Manifest lists LAST; latest only with --latest.
push_list "$IMAGE:$VERSION"
push_list "$IMAGE:$MAJOR.$MINOR"
if [ "$LATEST" = 1 ]; then
  push_list "$IMAGE:latest"
fi

echo "$FINAL_DIGEST"
