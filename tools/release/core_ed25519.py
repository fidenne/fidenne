# SPDX-License-Identifier: Apache-2.0
"""Offline detached signatures for the exact SHA256SUMS produced by repro-build.sh.

Verification is signature-first: SHA256SUMS.sig is checked against SHA256SUMS
before any listed file is read. Every SHA256SUMS line is then checked strictly
(hash, two-space separator, safe relative name, no duplicates), listed files
must not be symlinks and must resolve inside the distribution folder, and
every file in the folder must be listed. The pinned public key lives next to
this file (tools/release/core_public_key.txt); there is no key override.
"""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

try:
    from cryptography.exceptions import InvalidSignature, UnsupportedAlgorithm
    from cryptography.hazmat.primitives import serialization as ser
    from cryptography.hazmat.primitives.asymmetric.ed25519 import (
        Ed25519PrivateKey, Ed25519PublicKey,
    )
    _HAVE_CRYPTOGRAPHY = True
except ModuleNotFoundError:
    InvalidSignature = type("InvalidSignature", (Exception,), {})
    UnsupportedAlgorithm = type("UnsupportedAlgorithm", (Exception,), {})
    ser = None
    Ed25519PrivateKey = None
    Ed25519PublicKey = None
    _HAVE_CRYPTOGRAPHY = False

TOOLS = Path(__file__).resolve().parent
MAX_MANIFEST = 65536
# RFC 8410 SPKI DER prefix for a raw 32-byte Ed25519 public key.
ED25519_SPKI_PREFIX = bytes.fromhex("302a300506032b6570032100")


def read_file(path, limit):
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"missing or unsafe {path.name}")
    with path.open("rb") as f:
        data = f.read(limit + 1)
    if len(data) > limit:
        raise ValueError(f"oversized {path.name}")
    return data


def decode(path, length):
    text = read_file(path, 4 * ((length + 2) // 3) + 1)
    if text.endswith(b"\n"):
        text = text[:-1]
    try:
        data = base64.b64decode(text, validate=True)
    except Exception:
        raise ValueError(f"invalid {path.name}") from None
    if len(data) != length or base64.b64encode(data) != text:
        raise ValueError(f"invalid {path.name}")
    return data


def find_openssl():
    for cand in (os.environ.get("OPENSSL"), shutil.which("openssl"),
                 "/usr/bin/openssl", "/usr/local/bin/openssl",
                 r"C:\Program Files\Git\usr\bin\openssl.exe"):
        if cand and Path(cand).exists():
            return cand
    return None


def verify_with_openssl(public_raw, signature, manifest):
    """Verify an Ed25519 signature with openssl pkeyutl -verify -rawin.

    Used only when the `cryptography` module is unavailable (e.g. a minimal
    offline container). Fails closed on any error; no check is relaxed.
    """
    if len(public_raw) != 32:
        raise ValueError("invalid public key length")
    if len(signature) != 64:
        raise ValueError("invalid signature length")
    der = ED25519_SPKI_PREFIX + public_raw
    with tempfile.TemporaryDirectory(prefix="fidenne-ed25519-") as tmp:
        pub = Path(tmp) / "pub.der"
        sig = Path(tmp) / "sig.bin"
        data = Path(tmp) / "data"
        pub.write_bytes(der)
        sig.write_bytes(signature)
        data.write_bytes(manifest)
        openssl = find_openssl()
        if not openssl:
            raise ValueError("openssl verification unavailable")
        try:
            result = subprocess.run(
                [openssl, "pkeyutl", "-verify", "-pubin", "-inkey", str(pub),
                 "-rawin", "-in", str(data), "-sigfile", str(sig)],
                capture_output=True, timeout=30)
        except (OSError, subprocess.SubprocessError):
            raise ValueError("openssl verification unavailable") from None
        if result.returncode != 0:
            raise ValueError("invalid Core Ed25519 signature")


def parse_manifest(manifest):
    entries = []
    seen = set()
    for line in manifest.splitlines():
        match = re.fullmatch(rb"([a-f0-9]{64})  ([A-Za-z0-9._/-]{1,200})", line)
        if not match:
            raise ValueError("unexpected SHA256SUMS format")
        name = match[2].decode("ascii")
        parts = name.split("/")
        if any(part in ("", ".", "..") for part in parts):
            raise ValueError(f"unsafe path in SHA256SUMS: {name}")
        if name in seen:
            raise ValueError(f"duplicate entry in SHA256SUMS: {name}")
        seen.add(name)
        entries.append((match[1].decode("ascii"), name))
    if not entries:
        raise ValueError("empty SHA256SUMS")
    return entries


def check_files(dist, manifest):
    entries = parse_manifest(manifest)
    listed = {name for _, name in entries}
    for expected, name in entries:
        # Reject a symlink at any component along the listed path.
        current = dist
        for part in name.split("/"):
            current = current / part
            if current.is_symlink():
                raise ValueError(f"symlink in listed path: {name}")
        try:
            resolved = (dist / name).resolve(strict=True)
        except OSError:
            raise ValueError(f"missing {name}") from None
        if resolved == dist or dist not in resolved.parents:
            raise ValueError(f"listed path escapes distribution: {name}")
        if not resolved.is_file():
            raise ValueError(f"missing or unsafe {name}")
        digest = hashlib.sha256()
        with resolved.open("rb") as f:
            for block in iter(lambda: f.read(1024 * 1024), b""):
                digest.update(block)
        if digest.hexdigest() != expected:
            raise ValueError(f"checksum mismatch for {name}")
    # Every other file in the distribution must be listed; symlinks are
    # unexpected here too.
    for root, dirs, files in os.walk(dist, followlinks=False):
        for entry in sorted(dirs + files):
            path = Path(root) / entry
            rel = path.relative_to(dist).as_posix()
            if path.is_symlink():
                raise ValueError(f"unexpected symlink in distribution: {rel}")
            if entry in files and rel not in listed and rel not in ("SHA256SUMS", "SHA256SUMS.sig"):
                raise ValueError(f"unlisted file in distribution: {rel}")


def extract_version(dist, entries):
    # core-compat.json latest, then BUILDINFO* version=, then a filename.
    for _, name in entries:
        if name == "core-compat.json":
            try:
                data = json.loads((dist / name).read_bytes())
            except (OSError, ValueError):
                continue
            latest = data.get("latest") if isinstance(data, dict) else None
            if isinstance(latest, str) and latest:
                return latest
    for _, name in entries:
        if Path(name).name.startswith("BUILDINFO"):
            try:
                text = (dist / name).read_text(errors="ignore")
            except OSError:
                continue
            for line in text.splitlines():
                if line.startswith("version=") and len(line) > 8:
                    return line[8:].strip()
    for _, name in entries:
        m = re.match(r"fidenne-core-([0-9][0-9A-Za-z._-]*)-", name)
        if m:
            return m.group(1)
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dist", type=Path, required=True)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--verify", action="store_true")
    action.add_argument("--sign", type=Path)
    args = parser.parse_args()
    dist = args.dist.resolve(strict=True)
    pin = decode(TOOLS / "core_public_key.txt", 32)
    manifest = read_file(dist / "SHA256SUMS", MAX_MANIFEST)
    if args.verify:
        # Signature first: verify before reading any listed file.
        signature = decode(dist / "SHA256SUMS.sig", 64)
        if _HAVE_CRYPTOGRAPHY:
            public = Ed25519PublicKey.from_public_bytes(pin)
            try:
                public.verify(signature, manifest)
            except InvalidSignature:
                raise ValueError("invalid Core Ed25519 signature") from None
        else:
            verify_with_openssl(pin, signature, manifest)
        check_files(dist, manifest)
        print("Core Ed25519 signature and checksums verified")
        version = extract_version(dist, parse_manifest(manifest))
        if version:
            print(f"version {version}")
        return

    if not _HAVE_CRYPTOGRAPHY:
        raise ValueError("cryptography is required to sign")
    private = args.sign.resolve(strict=True)
    if TOOLS.parents[1] in private.parents or dist in private.parents:
        raise ValueError("keep the Core key outside the checkout and release directory")
    try:
        key = ser.load_pem_private_key(read_file(private, 4096), password=None)
    except (ValueError, TypeError, UnsupportedAlgorithm):
        raise ValueError("cannot load Core signing key") from None
    if not isinstance(key, Ed25519PrivateKey) or key.public_key().public_bytes(
            ser.Encoding.Raw, ser.PublicFormat.Raw) != pin:
        raise ValueError("signing key does not match the Core public key")
    check_files(dist, manifest)
    raw = key.sign(manifest)
    Ed25519PublicKey.from_public_bytes(pin).verify(raw, manifest)
    signature = dist / "SHA256SUMS.sig"
    if signature.is_symlink() or signature.exists():
        raise ValueError("SHA256SUMS.sig already exists")
    with signature.open("xb") as out:
        out.write(base64.b64encode(raw) + b"\n")
    print("signed SHA256SUMS.sig")


if __name__ == "__main__":
    try:
        main()
    except InvalidSignature:
        sys.exit("invalid Core Ed25519 signature")
    except (ValueError, OSError, UnsupportedAlgorithm) as exc:
        sys.exit(f"Core Ed25519 failed: {exc}")
