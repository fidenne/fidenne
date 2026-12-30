#!/usr/bin/env bash
# Builds a release folder for the FIDENNE Core (one architecture per run).
#
#   tools/release/bundle.sh --out <dir> [--arch amd64|arm64] [--ref <git ref>]
#
# Requires a clean checkout of --ref. Reads tools/release/core-release.json and
# requires a pinned base image digest for the architecture; without one it
# prints "base digest missing" and exits 65. Then: repro-build.sh, the .deb,
# a pinned docker image exported as an OCI archive, an image SBOM, templates,
# and core-compat.json + SHA256SUMS. Running again for the other architecture
# into the same --out preserves the first architecture's files and entry.
set -euo pipefail
export TZ=UTC LC_ALL=C LANG=C
umask 022

REPO=$(cd "$(dirname "$0")/../.." && pwd)
OUT= ARCH=amd64 REF=HEAD
case "$(uname -m)" in
  x86_64|amd64) ARCH=amd64 ;;
  aarch64|arm64) ARCH=arm64 ;;
esac
while [ $# -gt 0 ]; do
  case $1 in
    --out) OUT=${2:?--out requires a directory}; shift 2 ;;
    --arch) ARCH=${2:?--arch requires amd64 or arm64}; shift 2 ;;
    --ref) REF=${2:?--ref requires a git ref}; shift 2 ;;
    *) echo "unknown option $1" >&2; exit 64 ;;
  esac
done
[ -n "$OUT" ] || { echo "--out required" >&2; exit 64; }
case "$ARCH" in amd64|arm64) ;; *) echo "--arch must be amd64 or arm64" >&2; exit 64 ;; esac

# Refuse a dirty working tree: releases must come from committed sources.
TREE_STATUS=$(git -C "$REPO" status --porcelain)
if [ -n "$TREE_STATUS" ]; then
  echo "working tree is dirty; commit or clean before bundling" >&2
  exit 1
fi

PY=python3
if ! python3 --version >/dev/null 2>&1; then PY=python; fi
command -v "$PY" >/dev/null || { echo "python3 is required" >&2; exit 69; }
TMP=$(mktemp -d "${TMPDIR:-/tmp}/fidenne-bundle.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
RELEASE_JSON="$REPO/tools/release/core-release.json"
[ -f "$RELEASE_JSON" ] || { echo "base digest missing" >&2; exit 65; }
"$PY" - "$RELEASE_JSON" "$ARCH" > "$TMP/vals" <<'PYEOF'
import json, sys
try:
    with open(sys.argv[1]) as f:
        data = json.load(f)
except Exception:
    data = {}
print(data.get("base_image", "") or "")
print(data.get("apt_snapshot", "") or "")
print((data.get("base_digest") or {}).get(sys.argv[2], "") or "")
PYEOF
read -r BASE_IMAGE < "$TMP/vals"
read -r APT_SNAPSHOT < <(sed -n '2p' "$TMP/vals")
read -r DIGEST < <(sed -n '3p' "$TMP/vals")
if ! [[ "$DIGEST" =~ ^sha256:[0-9a-f]{64}$ ]]; then
  echo "base digest missing" >&2
  exit 65
fi

# Pin the ref once. The release policy and driver come from this checkout,
# so refuse another revision and export the very same commit for Docker,
# packaging and templates, even if a branch advances during the build.
COMMIT=$(git -C "$REPO" rev-parse --verify --end-of-options "$REF^{commit}")
HEAD_COMMIT=$(git -C "$REPO" rev-parse --verify HEAD^{commit})
if [ -z "$COMMIT" ] || [ "$COMMIT" != "$HEAD_COMMIT" ]; then
  echo "--ref must match HEAD; check out the requested commit first" >&2
  exit 1
fi
INPUTS="$TMP/source"
mkdir "$INPUTS"
git -C "$REPO" archive "$COMMIT" | tar -x -C "$INPUTS"
cmp "$RELEASE_JSON" "$INPUTS/tools/release/core-release.json" || {
  echo "release policy differs from the selected commit" >&2
  exit 1
}

case "$(uname -m)" in x86_64|amd64) HOST_ARCH=amd64 ;; aarch64|arm64) HOST_ARCH=arm64 ;; *) HOST_ARCH=unknown ;; esac
EMULATED=0
if [ "$HOST_ARCH" != "$ARCH" ]; then EMULATED=1; fi
mkdir -p "$OUT"

echo "== repro build ($REF) for $ARCH"
"$REPO/tools/release/repro-build.sh" --ref "$COMMIT" --out "$TMP/repro"
BUILDINFO="$TMP/repro/BUILDINFO"
[ -f "$BUILDINFO" ] || { echo "repro-build produced no BUILDINFO" >&2; exit 1; }
VERSION=$(sed -n 's/^version=//p' "$BUILDINFO" | head -1)
[ -n "$VERSION" ] || { echo "no version in BUILDINFO" >&2; exit 1; }
grep -Fxq "commit=$COMMIT" "$BUILDINFO" || { echo "repro commit mismatch" >&2; exit 1; }
grep -Fxq "arch=$ARCH" "$BUILDINFO" || { echo "repro architecture mismatch" >&2; exit 1; }
TAR="$TMP/repro/fidenne-core-$VERSION-linux-$ARCH.tar.gz"
[ -f "$TAR" ] || { echo "repro-build produced no matching tarball" >&2; exit 1; }

echo "== .deb"
mkdir -p "$TMP/deb"
DEB="$TMP/deb/fidenne-core_${VERSION}_${ARCH}.deb"
"$INPUTS/packaging/deb/build-deb.sh" "$TAR" "$DEB"
[ -f "$DEB" ] || { echo "build-deb produced no .deb" >&2; exit 1; }
[ "$(dpkg-deb -f "$DEB" Architecture)" = "$ARCH" ] || { echo "deb architecture mismatch" >&2; exit 1; }
[ "$(dpkg-deb -f "$DEB" Version)" = "$VERSION" ] || { echo "deb version mismatch" >&2; exit 1; }

echo "== docker image ($BASE_IMAGE@$DIGEST, apt snapshot ${APT_SNAPSHOT:-none})"
TAG="fidenne-core:$VERSION-$ARCH"
OCI_TAR="$TMP/image.tar"
OCI_NAME="fidenne-core-$VERSION-$ARCH.oci.tar.gz"
if command -v docker >/dev/null && docker buildx version >/dev/null 2>&1; then
  docker buildx build --platform "linux/$ARCH" \
    --build-arg "BASE_IMAGE=$BASE_IMAGE@$DIGEST" \
    --build-arg "APT_SNAPSHOT=$APT_SNAPSHOT" \
    --build-arg FIDENNE_TEST_HOOKS=OFF \
    --provenance=false \
    -f "$INPUTS/docker/Dockerfile" \
    --output "type=oci,dest=$OCI_TAR" "$INPUTS"
  SOURCE=buildx
else
  echo "docker buildx unavailable; falling back to docker/build-image.sh + docker save" >&2
  "$INPUTS/docker/build-image.sh" --platform "linux/$ARCH" --tag "$TAG" \
    --build-arg "BASE_IMAGE=$BASE_IMAGE@$DIGEST" \
    --build-arg "APT_SNAPSHOT=$APT_SNAPSHOT"
  docker save "$TAG" > "$OCI_TAR"
  SOURCE=save
fi
DPKG_LIST="$TMP/dpkg-list.tsv"
"$PY" - "$OCI_TAR" "$DPKG_LIST" "$ARCH" "$SOURCE" > "$TMP/image-digest" <<'PYEOF'
import hashlib, io, json, re, sys, tarfile
oci, out_path, arch, source = sys.argv[1:]

def blob(desc):
    digest = desc["digest"]
    if not re.fullmatch(r"sha256:[0-9a-f]{64}", digest):
        raise ValueError("invalid OCI digest")
    data = outer.extractfile("blobs/sha256/" + digest[7:]).read()
    if len(data) != desc["size"]:
        raise ValueError("OCI blob size mismatch")
    if hashlib.sha256(data).hexdigest() != digest[7:]:
        raise ValueError("OCI blob digest mismatch")
    return data

def dpkg_status(layers):
    # The status file is a complete snapshot. Never merge removed packages
    # back in from older layers, including after an OCI whiteout.
    status = "var/lib/dpkg/status"
    masks = {".wh..wh..opq"}
    parent = ""
    for part in status.split("/"):
        masks.add(parent + ".wh." + part)
        parent += part + "/"
        masks.add(parent + ".wh..wh..opq")
    # Verify every referenced blob, even when a later layer replaces status.
    snapshot = b""
    for layer in layers:
        with tarfile.open(fileobj=io.BytesIO(blob(layer)), mode="r:*") as tf:
            entries = {m.name.removeprefix("./"): m for m in tf}
            if status in entries:
                snapshot = tf.extractfile(entries[status]).read()
            elif masks.intersection(entries):
                snapshot = b""
    return snapshot.decode()

try:
    with tarfile.open(oci, "r:*") as outer:
        if source == "save" and "index.json" not in outer.getnames():
            # Classic docker save has no OCI manifest digest. Never use a
            # config ID or archive checksum as a substitute for one.
            sys.exit(0)
        desc, = json.load(outer.extractfile("index.json"))["manifests"]
        manifest = json.loads(blob(desc))
        config = json.loads(blob(manifest["config"]))
        if config["architecture"] != arch or config["os"] != "linux":
            raise ValueError("image architecture mismatch")
        text = dpkg_status(manifest["layers"])
        print(desc["digest"])
except Exception as exc:
    sys.exit(f"could not extract dpkg list from OCI archive: {exc}")

packages = []
for stanza in re.split(r"\n[ \t]*\n", text):
    fields = {}
    for line in stanza.splitlines():
        if line and not line[0].isspace():
            key, _, value = line.partition(":")
            fields[key] = value.strip()
    if fields.get("Status") == "install ok installed":
        packages.append((fields["Package"], fields["Version"]))
if not packages:
    sys.exit("no dpkg packages found in OCI archive")
with open(out_path, "w") as f:
    for pkg, version in sorted(packages):
        f.write(f"{pkg}\t{version}\n")
PYEOF
IMAGE_DIGEST=$(cat "$TMP/image-digest")
if [ -z "$IMAGE_DIGEST" ]; then
  echo "legacy Docker archive lacks an OCI manifest digest; push unavailable" >&2
  docker run --rm --platform "linux/$ARCH" --entrypoint /usr/bin/dpkg-query "$TAG" \
    -W -f='${Status}\t${Package}\t${Version}\n' |
    awk -F '\t' '$1 == "install ok installed" { print $2 "\t" $3 }' > "$DPKG_LIST"
fi
[ -s "$DPKG_LIST" ] || { echo "no image package list produced" >&2; exit 1; }

echo "== image SBOM"
"$PY" "$INPUTS/tools/release/sbom.py" --image "$DPKG_LIST" --arch "$ARCH" --version "$VERSION" \
  > "$OUT/fidenne-core-$VERSION-$ARCH.spdx.json"

echo "== templates"
mkdir -p "$OUT/templates"
cp "$INPUTS/docker/compose.yaml" "$OUT/templates/compose.yaml"
cp -r "$INPUTS/packaging/nas" "$OUT/templates/"
cp "$INPUTS/README.md" "$OUT/templates/README.md"
mkdir -p "$OUT/templates/LICENSES"
for f in LICENSE NOTICE LICENSING.md CONTRIBUTING.md THIRD_PARTY_NOTICES.md \
         LICENSES/Apache-2.0.txt LICENSES/GPL-3.0-only.txt; do
  test -s "$INPUTS/$f"
  cp "$INPUTS/$f" "$OUT/templates/$f"
done
cmp "$OUT/templates/LICENSE" "$OUT/templates/LICENSES/GPL-3.0-only.txt"

echo "== release files"
gzip -n -c "$OCI_TAR" > "$OUT/$OCI_NAME"
cp "$TAR" "$OUT/"
cp "$DEB" "$OUT/"
cp "$TMP/repro/fidenne-core-$VERSION.spdx.json" "$OUT/fidenne-core-$VERSION-linux-$ARCH.spdx.json"
cp "$BUILDINFO" "$OUT/BUILDINFO-$ARCH"
if [ -n "$IMAGE_DIGEST" ]; then
  printf 'image_digest=%s\n' "$IMAGE_DIGEST" >> "$OUT/BUILDINFO-$ARCH"
fi
if [ "$EMULATED" = 1 ]; then
  printf 'emulated=true\n' >> "$OUT/BUILDINFO-$ARCH"
fi

echo "== core-compat.json"
IMAGE_SHA=$(sha256sum "$OUT/$OCI_NAME" | cut -c1-64)
"$PY" - "$OUT" "$VERSION" "$ARCH" "$OCI_NAME" "$IMAGE_SHA" <<'PYEOF'
import json, sys
out, version, arch, image, sha = sys.argv[1:6]
path = f"{out}/core-compat.json"
try:
    with open(path) as f:
        data = json.load(f)
    if not isinstance(data, dict) or not isinstance(data.get("files"), dict):
        data = {}
except (OSError, ValueError):
    data = {}
files = dict(data.get("files") or {})
files[arch] = {"image": image, "sha256": sha}
doc = {
    "schema": 1,
    "latest": version,
    "protocol": ["fidenne-core.1"],
    "min_app": version,
    "min_supported_core": "0.1.0",
    "files": files,
}
with open(path, "w") as f:
    json.dump(doc, f, indent=2, sort_keys=True)
    f.write("\n")
PYEOF

echo "== SHA256SUMS"
(
  cd "$OUT"
  # Keep the verifier's two-space separator even on hosts with a binary marker.
  find . -type f ! -path ./SHA256SUMS ! -path ./SHA256SUMS.sig ! -path ./SHA256SUMS.tmp |
    sed 's|^\./||' | LC_ALL=C sort |
    while IFS= read -r f; do sha256sum -- "$f"; done |
    sed -E 's/^([0-9a-f]{64}) \*/\1  /' > SHA256SUMS.tmp
  sha256sum --check --status SHA256SUMS.tmp
  mv SHA256SUMS.tmp SHA256SUMS
)
echo "== done: $OUT"
cat "$OUT/SHA256SUMS"
