# SPDX-License-Identifier: Apache-2.0
"""C-REGISTRY push-image checks, using only python3 + openssl (no `cryptography`).

Throwaway Ed25519 keys are generated with `openssl genpkey -algorithm
ED25519` exactly like test_bundle.py; tools/release is copied to a temp dir
and only the temp copy's core_public_key.txt is replaced. A fake `docker`
executable on PATH logs every invocation to a JSONL file and is driven by
FAKE_MANIFEST_MODE / FAKE_DOCKER_FAIL_PUSH env flags. No real network,
registry, or docker daemon is used.
"""
import base64
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[2] / "tools/release"
SPKI_PREFIX = bytes.fromhex("302a300506032b6570032100")
IMAGE = "ghcr.io/testowner/fidenne-core"
OTHER_DIGEST = "sha256:" + "c" * 64
SECRETS = {
    "GITHUB_TOKEN": "gh-secret-11111",
    "GH_TOKEN": "gh-token-22222",
    "DOCKER_TOKEN": "docker-token-33333",
    "REGISTRY_TOKEN": "registry-token-44444",
    "DOCKER_PASSWORD": "docker-password-55555",
}


def find_openssl():
    for cand in (os.environ.get("OPENSSL"), shutil.which("openssl"),
                 "/usr/bin/openssl", "/usr/local/bin/openssl",
                 r"C:\Program Files\Git\usr\bin\openssl.exe"):
        if cand and Path(cand).exists():
            return cand
    return None


def find_bash():
    for cand in (r"C:\Program Files\Git\bin\bash.exe", "/usr/bin/bash", "/bin/bash",
                 shutil.which("bash")):
        if cand and "WindowsApps" not in cand and Path(cand).exists():
            return cand
    return None


OPENSSL = find_openssl()
BASH = find_bash()


def bash_path(p):
    s = Path(p).as_posix()
    if len(s) >= 3 and s[1] == ":" and s[0].isalpha() and s[2] == "/":
        return "/" + s[0].lower() + s[2:]
    return s


def run_openssl(*args, check=True):
    result = subprocess.run([OPENSSL, *args], capture_output=True, timeout=30)
    if check and result.returncode != 0:
        raise AssertionError(f"openssl {' '.join(args)} failed: {result.stderr!r}")
    return result


def generate_key(root):
    priv = root / "throwaway-key.pem"
    run_openssl("genpkey", "-algorithm", "ED25519", "-out", str(priv))
    der_path = root / "throwaway-key.der"
    run_openssl("pkey", "-in", str(priv), "-pubout", "-outform", "DER", "-out", str(der_path))
    der = der_path.read_bytes()
    if not der.startswith(SPKI_PREFIX) or len(der) != 44:
        raise AssertionError(f"unexpected Ed25519 SPKI DER: {der.hex()}")
    return priv, der[len(SPKI_PREFIX):]


def sign_file(priv, data_path, sig_path):
    run_openssl("pkeyutl", "-sign", "-inkey", str(priv), "-rawin",
                "-in", str(data_path), "-out", str(sig_path))
    raw = sig_path.read_bytes()
    if len(raw) != 64:
        raise AssertionError(f"openssl signature length {len(raw)} != 64")
    return raw


def descriptor(data):
    return {"digest": "sha256:" + hashlib.sha256(data).hexdigest(), "size": len(data)}


def image_blobs(arch):
    config = json.dumps({"architecture": arch, "os": "linux"}).encode()
    manifest = json.dumps({"schemaVersion": 2, "config": descriptor(config), "layers": []}).encode()
    return manifest, config


AMD64_DIGEST, AMD64_ID = [descriptor(b)["digest"] for b in image_blobs("amd64")]
ARM64_DIGEST, ARM64_ID = [descriptor(b)["digest"] for b in image_blobs("arm64")]


def make_oci_archive(path, arch, fault=None):
    manifest, config = image_blobs(arch)
    entries = [descriptor(manifest)]
    if fault == "ambiguous":
        entries *= 2
    index = json.dumps({"schemaVersion": 2, "manifests": entries}).encode()
    with tarfile.open(path, "w:gz") as tf:
        def add(name, raw):
            info = tarfile.TarInfo(name)
            info.size = len(raw)
            tf.addfile(info, io.BytesIO(raw))

        add("index.json", index)
        for data in (manifest, config):
            if data == config and fault == "missing":
                continue
            name = "blobs/sha256/" + descriptor(data)["digest"][7:]
            if (fault == "config" and data == config) or (fault == "manifest" and data == manifest):
                data = data[:-1] + b" "
            add(name, data)


FAKE_DOCKER = r'''#!/bin/sh
log_file=${FAKE_DOCKER_LOG:-}
if [ -n "$log_file" ]; then
  json_escape() {
    printf '%s' "$1" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/\t/\\t/g'
  }
  line='{"argv":['
  first=1
  for a in "$@"; do
    if [ "$first" = 1 ]; then first=0; else line="$line,"; fi
    line="$line\"$(json_escape "$a")\""
  done
  line="$line]}"
  printf '%s\n' "$line" >> "$log_file" 2>/dev/null || true
fi
case "${1:-}" in
  load|tag|info)
    exit 0 ;;
  inspect)
    last=""
    for a in "$@"; do last="$a"; done
    case "$last" in
      @@AMD64_ID@@|@@ARM64_ID@@) printf '%s\n' "${FAKE_INSPECT_ID:-$last}" ;;
      *) exit 1 ;;
    esac
    exit 0 ;;
  push)
    if [ -n "${FAKE_DOCKER_FAIL_PUSH:-}" ]; then
      case "${2:-}" in
        *"$FAKE_DOCKER_FAIL_PUSH"*) echo "connection lost while pushing" >&2; exit 1 ;;
      esac
    fi
    exit 0 ;;
  manifest)
    case "${2:-}" in
      inspect)
        case "${FAKE_MANIFEST_MODE:-}" in
          unauth) echo "unauthorized: authentication required" >&2; exit 1 ;;
          same)
            [ "$3" = --verbose ] || exit 1
            case "$4" in
              *-amd64) printf '{"Descriptor":{"digest":"@@AMD64_DIGEST@@"}}\n' ;;
              *-arm64) printf '{"Descriptor":{"digest":"@@ARM64_DIGEST@@"}}\n' ;;
              *) exit 1 ;;
            esac
            exit 0 ;;
          different) printf '{"Descriptor":{"digest":"@@OTHER_DIGEST@@"}}\n'; exit 0 ;;
          ambiguous) printf '{"config":{"digest":"@@AMD64_DIGEST@@"}}\n'; exit 0 ;;
          unavailable) echo "registry unavailable" >&2; exit 1 ;;
        esac
        echo "manifest unknown: tag not found" >&2
        exit 1 ;;
      create|push) exit 0 ;;
      *) exit 0 ;;
    esac
    ;;
  *) exit 0 ;;
esac
'''


class PushFixture(unittest.TestCase):
    mock_verifier = False

    def setUp(self):
        if not self.mock_verifier and not OPENSSL:
            self.skipTest("openssl not found")
        if not BASH:
            self.skipTest("bash not found")
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.root = root
        self.tools = root / "tools/release"
        self.tools.mkdir(parents=True)
        scripts = ("push-image.sh",)
        if not self.mock_verifier:
            scripts += ("verify.sh", "core_ed25519.py")
        for name in scripts:
            dst = self.tools / name
            dst.write_bytes((TOOLS / name).read_text(encoding="utf-8").encode())
            dst.chmod(0o755)
        if self.mock_verifier:
            verify = self.tools / "verify.sh"
            verify.write_bytes(b'#!/bin/sh\n[ "$1" = --dist ] && [ "$3" = --ed25519 ]\n')
            verify.chmod(0o755)
        else:
            self.private, self.public_raw = generate_key(root)
            self.pin = self.tools / "core_public_key.txt"
            self.pin.write_bytes(base64.b64encode(self.public_raw) + b"\n")
        self.dist = root / "dist"
        self.dist.mkdir()
        self.fake_bin = root / "fakebin"
        self.fake_bin.mkdir()
        fake = self.fake_bin / "docker"
        fake.write_bytes(FAKE_DOCKER.replace("@@AMD64_DIGEST@@", AMD64_DIGEST)
                                  .replace("@@ARM64_DIGEST@@", ARM64_DIGEST)
                                  .replace("@@AMD64_ID@@", AMD64_ID)
                                  .replace("@@ARM64_ID@@", ARM64_ID)
                                  .replace("@@OTHER_DIGEST@@", OTHER_DIGEST).encode())
        fake.chmod(0o755)
        self.shim_bin = root / "shimbin"
        self.shim_bin.mkdir()
        shim = self.shim_bin / "python3"
        shim.write_bytes((f'#!/bin/bash\nset -o pipefail\n"{bash_path(sys.executable)}" '
                          '-I -B "$@" | tr -d "\\r"\n').encode())
        shim.chmod(0o755)
        self.log = root / "docker.log"
        self.make_bundle()

    def make_bundle(self, omit_arch=None, emulated_arch=None,
                    wrong_digest_arch=None, sign_with=None):
        for p in list(self.dist.iterdir()):
            if p.is_dir() and not p.is_symlink():
                shutil.rmtree(p)
            else:
                p.unlink()
        digests = {"amd64": AMD64_DIGEST, "arm64": ARM64_DIGEST}
        for arch in ("amd64", "arm64"):
            if arch == omit_arch:
                continue
            archive_name = f"fidenne-core-0.2.0-{arch}.oci.tar.gz"
            make_oci_archive(self.dist / archive_name, arch)
            digest = OTHER_DIGEST if arch == wrong_digest_arch else digests[arch]
            lines = [f"version=0.2.0\narch={arch}\nimage_digest={digest}\n"]
            if arch == emulated_arch:
                lines.append("emulated=true\n")
            (self.dist / f"BUILDINFO-{arch}").write_bytes("".join(lines).encode())
        files = {}
        for arch in ("amd64", "arm64"):
            files[arch] = {"image": f"fidenne-core-0.2.0-{arch}.oci.tar.gz",
                           "sha256": "0" * 64}
        (self.dist / "core-compat.json").write_text(
            json.dumps({"schema": 1, "latest": "0.2.0",
                        "protocol": ["fidenne-core.1"], "min_app": "0.2.0",
                        "min_supported_core": "0.1.0", "files": files},
                       indent=2, sort_keys=True) + "\n")
        names = sorted(p.name for p in self.dist.iterdir() if p.is_file())
        manifest = self.dist / "SHA256SUMS"
        manifest.write_bytes(b"".join(
            hashlib.sha256((self.dist / n).read_bytes()).hexdigest().encode()
            + b"  " + n.encode() + b"\n" for n in names))
        if not self.mock_verifier:
            raw = sign_file(sign_with or self.private, manifest, self.root / "sig.bin")
            (self.dist / "SHA256SUMS.sig").write_bytes(base64.b64encode(raw) + b"\n")

    def run_push(self, *extra, **env_overrides):
        if self.log.exists():
            self.log.unlink()
        env = os.environ.copy()
        env.update(SECRETS)
        env["FAKE_DOCKER_LOG"] = bash_path(self.log)
        env.pop("FAKE_MANIFEST_MODE", None)
        env.pop("FAKE_DOCKER_FAIL_PUSH", None)
        env.pop("FAKE_INSPECT_ID", None)
        for key, value in env_overrides.items():
            if value is None:
                env.pop(key, None)
            else:
                env[key] = value
        env["TEST_PATH"] = f"{bash_path(self.fake_bin)}:{bash_path(self.shim_bin)}:/usr/bin:/bin"
        env["MOCK_DOCKER"] = bash_path(self.fake_bin / "docker")
        return subprocess.run(
            [BASH, "-c", 'export PATH="$TEST_PATH"; docker() { "$MOCK_DOCKER" "$@"; }; source "$0"',
             bash_path(self.tools / "push-image.sh"),
             "--bundle", bash_path(self.dist), "--image", IMAGE, *extra],
            capture_output=True, timeout=60, env=env)

    def log_entries(self):
        if not self.log.exists():
            return []
        return [json.loads(line) for line in self.log.read_text().splitlines() if line.strip()]

    def ops(self):
        result = []
        for entry in self.log_entries():
            argv = entry["argv"]
            if not argv:
                continue
            if argv[0] == "manifest" and len(argv) > 1:
                result.append("manifest " + argv[1])
            else:
                result.append(argv[0])
        return result


class MockIdentity(PushFixture):
    """Identity checks only. No keys, signing, daemon or network."""
    mock_verifier = True

    def test_distinct_manifest_and_config(self):
        dry = self.run_push()
        self.assertEqual(dry.returncode, 0, dry.stderr)
        self.assertEqual(self.ops(), [])
        result = self.run_push("--execute", FAKE_MANIFEST_MODE="same")
        self.assertEqual(result.returncode, 0, result.stderr)
        for arch, image_id in (("amd64", AMD64_ID), ("arm64", ARM64_ID)):
            self.assertIn(f"docker tag {image_id} {IMAGE}:0.2.0-{arch}", dry.stdout.decode())
            self.assertIn(["tag", image_id, f"{IMAGE}:0.2.0-{arch}"],
                          [entry["argv"] for entry in self.log_entries()])

    def test_missing_or_corrupt_evidence(self):
        for fault in ("missing", "ambiguous", "manifest", "config"):
            with self.subTest(fault=fault):
                make_oci_archive(self.dist / "fidenne-core-0.2.0-amd64.oci.tar.gz", "amd64", fault)
                result = self.run_push("--execute")
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertEqual(self.ops(), [])

    def test_wrong_manifest_in_buildinfo(self):
        info = self.dist / "BUILDINFO-arm64"
        original = info.read_bytes()
        for fault in (original.replace(ARM64_DIGEST.encode(), ARM64_ID.encode()),
                      original + f"image_digest={OTHER_DIGEST}\n".encode(),
                      b"version=0.2.0\narch=arm64\n"):
            with self.subTest(fault=fault):
                info.write_bytes(fault)
                result = self.run_push("--execute")
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertEqual(self.ops(), [])

    def test_explicit_missing_tag(self):
        result = self.run_push("--execute")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.ops().count("push"), 2)
        self.assertEqual(self.ops().count("manifest push"), 2)

    def test_manifest_not_accepted_as_image_id(self):
        result = self.run_push("--execute", FAKE_INSPECT_ID=AMD64_DIGEST)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("inspect", self.ops())
        self.assertNotIn("tag", self.ops())

    def test_refuse_unverified_remote(self):
        for mode in ("different", "ambiguous", "unavailable", "unauth"):
            with self.subTest(mode=mode):
                result = self.run_push("--execute", FAKE_MANIFEST_MODE=mode)
                self.assertEqual(result.returncode, 77 if mode == "unauth" else 1, result.stderr)
                self.assertNotIn("tag", self.ops())
                self.assertNotIn("push", self.ops())


class PushImage(PushFixture):
    def test_dry_run_prints_plan_and_final_digest_with_zero_docker_calls(self):
        result = self.run_push()
        self.assertEqual(result.returncode, 0, result.stderr)
        stdout = result.stdout.decode()
        last = stdout.rstrip("\n").splitlines()[-1]
        self.assertRegex(last, r"^sha256:[0-9a-f]{64}$")
        expected = "sha256:" + hashlib.sha256(
            f"amd64:{AMD64_DIGEST}\narm64:{ARM64_DIGEST}\n".encode()).hexdigest()
        self.assertEqual(last, expected)
        self.assertIn(f"docker push {IMAGE}:0.2.0-amd64", stdout)
        self.assertIn(f"docker push {IMAGE}:0.2.0-arm64", stdout)
        self.assertIn(f"docker manifest create {IMAGE}:0.2.0", stdout)
        self.assertIn(f"docker manifest push {IMAGE}:0.2.0", stdout)
        self.assertNotIn("latest", stdout)
        self.assertEqual(self.log_entries(), [])

    def test_execute_order_load_tag_push_then_manifest(self):
        result = self.run_push("--execute")
        self.assertEqual(result.returncode, 0, result.stderr)
        filtered = [op for op in self.ops()
                    if op in ("load", "tag", "push", "manifest create", "manifest push")]
        self.assertEqual(filtered, ["load", "load", "tag", "push", "tag", "push",
                                   "manifest create", "manifest push",
                                   "manifest create", "manifest push"])
        pushes = [e["argv"] for e in self.log_entries() if e["argv"][:1] == ["push"]]
        self.assertEqual(pushes, [["push", f"{IMAGE}:0.2.0-amd64"],
                                  ["push", f"{IMAGE}:0.2.0-arm64"]])
        for entry in self.log_entries():
            self.assertNotIn("latest", " ".join(entry["argv"]))

    def test_latest_only_with_flag(self):
        result = self.run_push("--execute", "--latest")
        self.assertEqual(result.returncode, 0, result.stderr)
        creates = [e["argv"] for e in self.log_entries()
                   if e["argv"][:2] == ["manifest", "create"]]
        pushes = [e["argv"] for e in self.log_entries()
                  if e["argv"][:2] == ["manifest", "push"]]
        self.assertEqual([c[2] for c in creates],
                         [f"{IMAGE}:0.2.0", f"{IMAGE}:0.2", f"{IMAGE}:latest"])
        self.assertEqual([p[-1] for p in pushes],
                         [f"{IMAGE}:0.2.0", f"{IMAGE}:0.2", f"{IMAGE}:latest"])

    def test_missing_signature_refused(self):
        (self.dist / "SHA256SUMS.sig").unlink()
        result = self.run_push()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual(self.log_entries(), [])

    def test_wrong_signature_refused(self):
        other_dir = self.root / "other"
        other_dir.mkdir()
        other_priv, _ = generate_key(other_dir)
        self.make_bundle(sign_with=other_priv)
        result = self.run_push("--execute")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual(self.log_entries(), [])

    def test_missing_architecture_refused(self):
        self.make_bundle(omit_arch="arm64")
        result = self.run_push("--execute")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual(self.log_entries(), [])

    def test_emulated_refused(self):
        self.make_bundle(emulated_arch="arm64")
        result = self.run_push("--execute")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertNotIn("push", self.ops())

    def test_digest_mismatch_refused(self):
        self.make_bundle(wrong_digest_arch="amd64")
        self.assertEqual(self.run_push().returncode, 1)
        result = self.run_push("--execute")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertNotIn("push", self.ops())

    def test_existing_tag_different_digest_refused(self):
        result = self.run_push("--execute", FAKE_MANIFEST_MODE="different")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertNotIn("push", self.ops())

    def test_existing_tag_same_digest_allowed(self):
        result = self.run_push("--execute", FAKE_MANIFEST_MODE="same")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("push", self.ops())

    def test_not_signed_in_exits_77(self):
        result = self.run_push("--execute", FAKE_MANIFEST_MODE="unauth")
        self.assertEqual(result.returncode, 77, result.stderr)
        self.assertIn("log in first", result.stderr.decode())
        self.assertNotIn("push", self.ops())

    def test_connection_lost_between_pushes_no_manifest(self):
        result = self.run_push("--execute", FAKE_DOCKER_FAIL_PUSH="arm64")
        self.assertEqual(result.returncode, 1, result.stderr)
        pushes = [e["argv"] for e in self.log_entries() if e["argv"][:1] == ["push"]]
        self.assertEqual(pushes, [["push", f"{IMAGE}:0.2.0-amd64"],
                                  ["push", f"{IMAGE}:0.2.0-arm64"]])
        self.assertNotIn("manifest create", self.ops())
        self.assertNotIn("manifest push", self.ops())

    def test_secret_hygiene(self):
        cases = []
        cases.append(self.run_push())
        cases.append(self.run_push("--execute"))
        (self.dist / "SHA256SUMS.sig").unlink()
        cases.append(self.run_push())
        for result in cases:
            combined = result.stdout.decode(errors="ignore") + result.stderr.decode(errors="ignore")
            for value in SECRETS.values():
                self.assertNotIn(value, combined)


if __name__ == "__main__":
    unittest.main()
