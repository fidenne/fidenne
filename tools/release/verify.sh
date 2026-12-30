#!/usr/bin/env bash
# Checks a FIDENNE Core release download (FR-SEC-06, AC-11).
#
#   verify.sh --dist <dir> --ed25519   official Core mode, pinned key, signature first
#   See docs/CORE-SIGNING.md. Legacy Cosign options:
#   verify.sh --dist <dir> --key <cosign.pub>
#   verify.sh --dist <dir> --identity <signer email or workflow URL> --issuer <OIDC issuer URL>
#   verify.sh --dist <dir> ... --rebuild <source-checkout>
#
# Cosign mode:
# 1. every file in SHA256SUMS matches
# 2. the cosign signature on SHA256SUMS is valid for the given key or identity
# 3. with --rebuild: builds the commit named in BUILDINFO from the given checkout
#    with repro-build.sh and compares the binaries' hashes with BUILDINFO
#    (needs the same Ubuntu release and the package versions listed in BUILDINFO)
set -euo pipefail
ED=0 DIST= KEY= ID= ISSUER= REBUILD= OFFLINE=0
while [ $# -gt 0 ]; do
  case $1 in
    --dist) DIST=$2; shift 2;;
    --ed25519) ED=1; shift;;
    --key) KEY=$2; shift 2;;
    --identity) ID=$2; shift 2;;
    --issuer) ISSUER=$2; shift 2;;
    --rebuild) REBUILD=$2; shift 2;;
    --offline) OFFLINE=1; shift;;
    *) echo "unknown option $1" >&2; exit 64;;
  esac
done
[ -n "$DIST" ] || { echo "--dist required" >&2; exit 64; }
if [ "$ED" = 1 ]; then
  if [ -n "$KEY$ID$ISSUER" ] || [ "$OFFLINE" = 1 ]; then
    echo "--ed25519 cannot be combined with Cosign options" >&2; exit 64
  fi
  python3 -I "$(dirname "$0")/core_ed25519.py" --dist "$DIST" --verify
else
  if [ -n "$KEY" ]; then
    [ -z "$ID" ] && [ -z "$ISSUER" ] || { echo "--key and --identity/--issuer are exclusive" >&2; exit 64; }
  else
    [ -n "$ID" ] && [ -n "$ISSUER" ] || { echo "give --key or both --identity and --issuer; signature verification is required" >&2; exit 64; }
  fi
  echo "== checksums"
  (cd "$DIST" && sha256sum -c SHA256SUMS)
  echo "== signature"
  command -v cosign >/dev/null || { echo "cosign not found" >&2; exit 69; }
  ARGS=(--bundle "$DIST/SHA256SUMS.sigstore.json")
  if [ -n "$KEY" ]; then ARGS+=(--key "$KEY"); else ARGS+=(--certificate-identity "$ID" --certificate-oidc-issuer "$ISSUER"); fi
  [ "$OFFLINE" = 1 ] && ARGS+=(--insecure-ignore-tlog=true)
  cosign verify-blob "${ARGS[@]}" "$DIST/SHA256SUMS"
fi
if [ -n "$REBUILD" ]; then
  echo "== rebuild"
  COMMIT=$(sed -n 's/^commit=//p' "$DIST/BUILDINFO")
  OUT=$(mktemp -d)
  "$REBUILD/tools/release/repro-build.sh" --ref "$COMMIT" --out "$OUT"
  bad=0
  while read -r _ name want; do
    got=$(sed -n "s/^sha256 $name //p" "$OUT/BUILDINFO")
    if [ "$got" = "$want" ]; then echo "   same  $name"; else echo "   DIFF  $name ($want vs $got)"; bad=1; fi
  done < <(grep '^sha256 ' "$DIST/BUILDINFO")
  if [ "$bad" = 1 ]; then
    echo "rebuild differs; compare package versions:"; diff <(grep '=' "$DIST/BUILDINFO") <(grep '=' "$OUT/BUILDINFO") || true
    exit 1
  fi
  echo "rebuilt binaries match the release"
fi
echo "OK"
