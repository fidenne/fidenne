# Core release signatures

Use detached Ed25519 for official Core server downloads. This supersedes the
Cosign recommendation in [RELEASE.md](RELEASE.md) for these downloads. The
older Cosign flags remain available for legacy bundles and container images.
Neither Ed25519 command contacts a registry, identity provider or public log.

## Verify a download

Use a trusted checkout obtained independently of the download. Run Bash and
Python 3 with the [cryptography Ed25519 API](https://cryptography.io/en/latest/hazmat/primitives/asymmetric/ed25519/)
available in isolated mode (tested on Ubuntu 24.04 with python3-cryptography
41.0.7). Put the files in a separate directory that other users cannot modify.

```sh
tools/release/verify.sh --dist ./download --ed25519
```

The verifier trusts only `tools/release/core_public_key.txt` in that checkout.
It authenticates the exact bytes of `SHA256SUMS` with `SHA256SUMS.sig` before
checking the archive, BUILDINFO and SPDX SBOM hashes in the order emitted by
`repro-build.sh`. Only those three named files are covered. Use only the
listed archive and check that its version and architecture are the ones you
intended to install. A valid signature alone cannot detect an older release.

Stop on any nonzero exit. Do not switch to a different key or mode to bypass
a failure. The existing optional `--rebuild` step runs after verification.

## Sign an approved build offline

The Core release custodian uses a dedicated Ed25519 key pair generated
independently of the application update key. The private file is PKCS#8 PEM
with owner-only access outside Git, build output and download directories.
Supply its path explicitly. Never put key contents in arguments, logs,
documentation, a release bundle or the repository.

```sh
tools/release/sign.sh --dist ./dist --ed25519-key "$CORE_KEY_PATH"
tools/release/verify.sh --dist ./dist --ed25519
```

Signing checks the key against the pinned public key and checks all three
hashes. It creates a new signature file without overwriting an existing one.
Like the app updater, Core uses standard Base64 for the raw 32-byte public
key and 64-byte Ed25519 signature. The signature covers the unmodified
manifest bytes including line endings. Keep the signing workspace private
and unchanged throughout both commands.

## Key custody and recovery

- Keep two encrypted offline backups on separate media in two independent
  locations. Disconnect each after writing it and keep its unlock material
  separate. Record custody and verification dates privately.
- [검토 필요] The owner must confirm both copies and test each independently.
  On an isolated host restore one copy at a time into restricted storage.
  Compare the derived public key to the trusted pin, sign a fresh random
  challenge, verify it and check that changing a byte causes rejection.
  Remove the temporary restored copy and disconnect the medium.
- If a check fails or compromise is suspected, suspend signing and arrange
  an independently reviewed public key replacement. Never substitute the
  application update key.

## Local regression test

```sh
cmake -S tests/release -B build/release-checks
ctest --test-dir build/release-checks --output-on-failure
```

This standalone suite uses throwaway keys and synthetic payloads. It does
not require the server build, access to a release key or an upload. Before
release, separately verify an approved signed bundle, then confirm rejection
on a disposable copy with one archive byte changed.
