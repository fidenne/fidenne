# SPDX-License-Identifier: Apache-2.0
"""Exercise the real CLIs with ephemeral keys and synthetic repro-build files."""
import base64
import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from cryptography.hazmat.primitives import serialization as ser
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

TOOLS = Path(__file__).resolve().parents[2] / "tools/release"
ARCHIVE = "fidenne-core-0.2.0-linux-amd64.tar.gz"
FILES = (ARCHIVE, "BUILDINFO", "fidenne-core-0.2.0.spdx.json")


def public(key):
    return key.public_key().public_bytes(ser.Encoding.Raw, ser.PublicFormat.Raw)


class Release(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.tools = root / "checkout/tools/release"
        self.tools.mkdir(parents=True)
        for name in ("sign.sh", "verify.sh", "core_ed25519.py"):
            shutil.copy(TOOLS / name, self.tools)
        self.key = Ed25519PrivateKey.generate()
        self.private = root / "separate key.pem"
        self.private.write_bytes(self.key.private_bytes(
            ser.Encoding.PEM, ser.PrivateFormat.PKCS8, ser.NoEncryption()))
        self.private.chmod(0o600)
        self.secret_line = self.private.read_bytes().splitlines()[1]
        self.pin = self.tools / "core_public_key.txt"
        self.pin.write_bytes(base64.b64encode(public(self.key)) + b"\n")
        self.dist = root / "release files"
        self.dist.mkdir()
        self.sums = self.dist / "SHA256SUMS"
        self.sig = self.dist / "SHA256SUMS.sig"
        for name in FILES:
            (self.dist / name).write_bytes(name.encode() + b"\x00")
        self.sums.write_bytes(b"".join(
            hashlib.sha256((self.dist / n).read_bytes()).hexdigest().encode()
            + b"  " + n.encode() + b"\n" for n in FILES))

    def cli(self, script, *args, ok=True):
        result = subprocess.run(
            ["bash", self.tools / script, "--dist", self.dist, *args],
            cwd=self.dist, capture_output=True, timeout=10)
        self.assertEqual(result.returncode == 0, ok, result.stderr)
        self.assertNotIn(self.secret_line, result.stdout + result.stderr)

    def sign(self, *args, ok=True):
        self.cli("sign.sh", "--ed25519-key", self.private, *args, ok=ok)

    def verify(self, *args, ok=True):
        self.cli("verify.sh", "--ed25519", *args, ok=ok)

    def test_round_trip_and_wire_format(self):
        self.sign()
        sig = base64.b64decode(self.sig.read_bytes().rstrip(b"\n"), validate=True)
        self.assertEqual(len(sig), 64)
        self.key.public_key().verify(sig, self.sums.read_bytes())
        self.private.unlink()
        self.verify()

    def test_wrong_signer_cannot_sign_or_replace_pin_from_download(self):
        other = Ed25519PrivateKey.generate()
        self.pin.write_bytes(base64.b64encode(public(other)))
        self.sign(ok=False)
        self.assertFalse(self.sig.exists())
        (self.dist / self.pin.name).write_bytes(base64.b64encode(public(self.key)))
        self.sig.write_bytes(base64.b64encode(self.key.sign(self.sums.read_bytes())))
        self.verify(ok=False)

    def test_missing_bad_and_noncanonical_signatures(self):
        self.sign()
        raw = self.key.sign(self.sums.read_bytes())
        self.sig.unlink()
        self.verify(ok=False)
        for bad in (b"", b"!", base64.b64encode(raw[:-1]),
                    base64.b64encode(bytes([raw[0] ^ 1]) + raw[1:]),
                    base64.b64encode(raw) + b"trailing"):
            with self.subTest(length=len(bad)):
                self.sig.write_bytes(bad)
                self.verify(ok=False)

    def test_tampering_and_resigning_wrong_checksums(self):
        self.sign()
        for name in FILES:
            with self.subTest(file=name):
                path = self.dist / name
                data = path.read_bytes()
                path.write_bytes(data + b"x")
                self.verify(ok=False)
                path.write_bytes(data)
        original = self.sums.read_bytes()
        self.sums.write_bytes(original.replace(b"  ", b" *"))
        self.verify(ok=False)
        self.sig.unlink()
        self.sums.write_bytes(original)
        (self.dist / ARCHIVE).write_bytes(b"changed")
        self.sign(ok=False)
        self.assertFalse(self.sig.exists())

    def test_replaced_payload_and_updated_manifest_still_fail(self):
        self.sign()
        path = self.dist / ARCHIVE
        digest = hashlib.sha256(path.read_bytes()).hexdigest().encode()
        path.write_bytes(b"replaced")
        self.sums.write_bytes(self.sums.read_bytes().replace(
            digest, hashlib.sha256(path.read_bytes()).hexdigest().encode()))
        self.verify(ok=False)

    def test_refuse_keys_inside_checkout_or_release(self):
        for folder in (self.dist, self.tools.parents[1]):
            with self.subTest(folder=folder.name):
                inside = folder / "key.pem"
                shutil.copy(self.private, inside)
                self.cli("sign.sh", "--ed25519-key", inside, ok=False)
                self.assertFalse(self.sig.exists())

    def test_even_signed_incomplete_manifest_is_rejected(self):
        self.sums.write_bytes(self.sums.read_bytes().splitlines(keepends=True)[0])
        self.sign(ok=False)
        self.sig.write_bytes(base64.b64encode(self.key.sign(self.sums.read_bytes())))
        self.verify(ok=False)

    def test_payload_symlink_is_not_a_release_file(self):
        self.sign()
        path = self.dist / ARCHIVE
        outside = self.dist.parent / ARCHIVE
        path.rename(outside)
        path.symlink_to(outside)
        self.verify(ok=False)
        self.sig.unlink()
        self.sign(ok=False)

    def test_missing_or_invalid_trusted_key(self):
        self.sign()
        self.pin.unlink()
        self.verify(ok=False)
        self.pin.write_bytes(b"bogus")
        self.verify(ok=False)

    def test_no_mixed_or_implicit_signers(self):
        self.sign("--keyless", ok=False)
        self.sign("--key", self.private, ok=False)
        self.sign()
        self.verify("--key", self.pin, ok=False)
        self.verify("--identity", "a", "--issuer", "b", ok=False)
        self.cli("verify.sh", ok=False)

    def test_no_overwrite_via_signature_symlink(self):
        self.sig.symlink_to(self.private)
        self.sign(ok=False)
        self.assertTrue(self.private.read_bytes().startswith(b"-----"))

    def test_shipped_pin_is_canonical_and_distinct_from_app(self):
        data = (TOOLS / "core_public_key.txt").read_bytes()
        raw = base64.b64decode(data.rstrip(b"\n"), validate=True)
        self.assertEqual(len(raw), 32)
        self.assertEqual(data, base64.b64encode(raw) + b"\n")
        # SHA-256 of the Windows update public key (not signing material).
        self.assertNotEqual(hashlib.sha256(raw).hexdigest(),
                            "30c5b7c527fd588fb2eb9198ee8a573f3b72c6a080e5d524b3c82289a14319f9")


if __name__ == "__main__":
    unittest.main()
