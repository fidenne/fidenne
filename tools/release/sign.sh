#!/usr/bin/env bash
# Signs a release made by tools/release/repro-build.sh (FR-SEC-06).
#
#   sign.sh --dist <dir> --ed25519-key <external-pem>   official Core SHA256SUMS.sig (offline)
#   See docs/CORE-SIGNING.md. Legacy Cosign options:
#   sign.sh --dist <dir> --key <cosign.key>              sign SHA256SUMS with a key pair
#   sign.sh --dist <dir> --keyless                        sign with Sigstore keyless (OIDC login,
#                                                         writes a PUBLIC entry to the Rekor log)
#   sign.sh --image <ref@sha256:...> --key <cosign.key>   sign a pushed container image by digest
#   sign.sh --image <ref@sha256:...> --keyless
#
# Signing SHA256SUMS covers the tarball, the SBOM and BUILDINFO, because each
# is listed there by hash. Cosign output: <dist>/SHA256SUMS.sigstore.json (bundle).
#
# Nothing here runs by itself: a release manager runs it on purpose. --no-tlog
# skips the public transparency log (for local tests with a throwaway key).
set -euo pipefail
EDKEY= DIST= IMAGE= KEY= KEYLESS=0 TLOG=1
while [ $# -gt 0 ]; do
  case $1 in
    --dist) DIST=$2; shift 2;;
    --image) IMAGE=$2; shift 2;;
    --ed25519-key) [ -n "$2" ] && [ -z "$EDKEY" ] || exit 64; EDKEY=$2; shift 2;;
    --key) KEY=$2; shift 2;;
    --keyless) KEYLESS=1; shift;;
    --no-tlog) TLOG=0; shift;;
    *) echo "unknown option $1" >&2; exit 64;;
  esac
done
if [ -n "$EDKEY" ]; then
  if [ -z "$DIST" ] || [ -n "$IMAGE$KEY" ] || [ "$KEYLESS" = 1 ] || [ "$TLOG" = 0 ]; then
    echo "use --ed25519-key with --dist only" >&2; exit 64
  fi
  exec python3 -I "$(dirname "$0")/core_ed25519.py" --dist "$DIST" --sign "$EDKEY"
fi
command -v cosign >/dev/null || { echo "cosign not found (https://docs.sigstore.dev/cosign/system_config/installation/)" >&2; exit 69; }
[ -n "$KEY" ] || [ "$KEYLESS" = 1 ] || { echo "choose --key <file> or --keyless" >&2; exit 64; }
[ -z "$KEY" ] || [ "$KEYLESS" = 0 ] || { echo "--key and --keyless are exclusive" >&2; exit 64; }
TLOGARG=(); [ "$TLOG" = 1 ] || TLOGARG=(--tlog-upload=false)
KEYARG=(); [ -n "$KEY" ] && KEYARG=(--key "$KEY")

if [ -n "$DIST" ]; then
  [ -f "$DIST/SHA256SUMS" ] || { echo "$DIST/SHA256SUMS missing; run repro-build.sh first" >&2; exit 66; }
  (cd "$DIST" && sha256sum -c --quiet SHA256SUMS) || { echo "SHA256SUMS does not match the files" >&2; exit 65; }
  cosign sign-blob --yes "${KEYARG[@]}" "${TLOGARG[@]}" --bundle "$DIST/SHA256SUMS.sigstore.json" "$DIST/SHA256SUMS" > /dev/null
  echo "signed: $DIST/SHA256SUMS.sigstore.json"
fi
if [ -n "$IMAGE" ]; then
  case $IMAGE in *@sha256:*) ;; *) echo "sign images by digest (ref@sha256:...), not by tag" >&2; exit 64;; esac
  cosign sign --yes "${KEYARG[@]}" "${TLOGARG[@]}" "$IMAGE"
fi
