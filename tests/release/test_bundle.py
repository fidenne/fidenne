# SPDX-License-Identifier: Apache-2.0
"""C-13 release bundle checks, using only python3 + openssl (no `cryptography`).

Throwaway Ed25519 keys are generated with `openssl genpkey -algorithm
ED25519`; the raw 32-byte public key is taken from the SPKI DER (the
12-byte RFC 8410 prefix is stripped) and signatures are made with
`openssl pkeyutl -sign -rawin`. tools/release is copied to a temp dir and
only the temp copy's core_public_key.txt is replaced.
"""
import base64
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[2] / "tools/release"
SPKI_PREFIX = bytes.fromhex("302a300506032b6570032100")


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
    """Path form Git Bash on Windows understands (C:/x -> /c/x)."""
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


def make_dist(dist, version, arch="amd64", extra_files=()):
    names = (f"fidenne-core-{version}-linux-{arch}.tar.gz", "BUILDINFO",
             f"fidenne-core-{version}.spdx.json") + tuple(extra_files)
    for name in names:
        p = dist / name
        p.parent.mkdir(parents=True, exist_ok=True)
        if name == "BUILDINFO":
            p.write_text(f"version={version}\narch={arch}\n")
        else:
            p.write_bytes(name.encode() + b"\x00")
    manifest = dist / "SHA256SUMS"
    manifest.write_bytes(b"".join(
        hashlib.sha256((dist / n).read_bytes()).hexdigest().encode() + b"  " + n.encode() + b"\n"
        for n in names))
    return names


def sha256sums_for(dist):
    """Deterministic SHA256SUMS over every file, as bundle.sh writes it."""
    names = sorted(p.relative_to(dist).as_posix() for p in dist.rglob("*")
                   if p.is_file() and not p.is_symlink()
                   and p.name not in ("SHA256SUMS", "SHA256SUMS.sig"))
    return b"".join(hashlib.sha256((dist / n).read_bytes()).hexdigest().encode()
                    + b"  " + n.encode() + b"\n" for n in sorted(names))


class Bundle(unittest.TestCase):
    def setUp(self):
        if not OPENSSL:
            self.skipTest("openssl not found")
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.root = root
        self.tools = root / "tools/release"
        shutil.copytree(TOOLS, self.tools)
        self.private, self.public_raw = generate_key(root)
        self.pin = self.tools / "core_public_key.txt"
        self.pin.write_bytes(base64.b64encode(self.public_raw) + b"\n")
        self.dist = root / "dist"
        self.dist.mkdir()
        self.names = make_dist(self.dist, "0.2.0")
        self.sign()

    def sign(self, data=None):
        data = data or self.dist / "SHA256SUMS"
        raw = sign_file(self.private, data, self.root / "sig.bin")
        (self.dist / "SHA256SUMS.sig").write_bytes(base64.b64encode(raw) + b"\n")
        return raw

    def verify(self):
        return subprocess.run(
            [sys.executable, "-I", str(self.tools / "core_ed25519.py"),
             "--dist", str(self.dist), "--verify"],
            capture_output=True, timeout=30)

    def test_valid_dist_prints_version(self):
        result = self.verify()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("version 0.2.0", result.stdout.decode())

    def test_changed_file_fails(self):
        (self.dist / self.names[0]).write_bytes(b"changed")
        self.assertNotEqual(self.verify().returncode, 0)

    def test_missing_file_fails(self):
        (self.dist / self.names[1]).unlink()
        self.assertNotEqual(self.verify().returncode, 0)

    def test_changed_sha256sums_fails_before_files(self):
        # Tamper the manifest (signature now invalid) and also delete a listed
        # file: signature must be checked first and verification must fail.
        (self.dist / "SHA256SUMS").write_bytes(b"0" * 64 + b"  " + self.names[0].encode() + b"\n")
        (self.dist / self.names[0]).unlink()
        self.assertNotEqual(self.verify().returncode, 0)

    def test_wrong_key_fails(self):
        other_dir = self.root / "other"
        other_dir.mkdir()
        _, other_raw = generate_key(other_dir)
        self.pin.write_bytes(base64.b64encode(other_raw) + b"\n")
        self.assertNotEqual(self.verify().returncode, 0)

    def test_63_byte_signature_fails(self):
        raw = self.dist.joinpath("SHA256SUMS.sig").read_bytes().rstrip(b"\n")
        (self.dist / "SHA256SUMS.sig").write_bytes(base64.b64encode(base64.b64decode(raw)[:-1]) + b"\n")
        self.assertNotEqual(self.verify().returncode, 0)

    def test_missing_signature_fails(self):
        (self.dist / "SHA256SUMS.sig").unlink()
        self.assertNotEqual(self.verify().returncode, 0)

    def test_dotdot_in_sha256sums_fails(self):
        outside = self.root / "outside.txt"
        outside.write_bytes(b"outside")
        manifest = self.dist / "SHA256SUMS"
        manifest.write_bytes(hashlib.sha256(outside.read_bytes()).hexdigest().encode()
                             + b"  ../outside.txt\n")
        self.sign()
        self.assertNotEqual(self.verify().returncode, 0)

    def test_symlink_escaping_fails(self):
        target = self.root / "target.txt"
        target.write_bytes(b"target")
        link = self.dist / self.names[0]
        link.unlink()
        try:
            link.symlink_to(target)
        except OSError:
            self.skipTest("symlink creation unavailable")
        manifest = self.dist / "SHA256SUMS"
        manifest.write_bytes(hashlib.sha256(target.read_bytes()).hexdigest().encode()
                             + b"  " + self.names[0].encode() + b"\n")
        self.sign()
        self.assertNotEqual(self.verify().returncode, 0)

    def test_duplicate_and_leading_slash_fail(self):
        manifest = self.dist / "SHA256SUMS"
        first = hashlib.sha256((self.dist / self.names[0]).read_bytes()).hexdigest().encode()
        second = hashlib.sha256((self.dist / self.names[1]).read_bytes()).hexdigest().encode()
        bad_manifests = (
            first + b"  " + self.names[0].encode() + b"\n"
            + first + b"  " + self.names[0].encode() + b"\n",
            second + b"  /" + self.names[1].encode() + b"\n",
        )
        for bad in bad_manifests:
            with self.subTest(bad=bad):
                manifest.write_bytes(bad)
                self.sign()
                self.assertNotEqual(self.verify().returncode, 0)

    def test_unlisted_extra_file_fails(self):
        (self.dist / "extra.txt").write_bytes(b"extra")
        self.assertNotEqual(self.verify().returncode, 0)

    def test_older_signed_version_prints_its_version(self):
        for name in list(self.dist.iterdir()):
            if name.name != "SHA256SUMS.sig":
                name.unlink()
        make_dist(self.dist, "0.1.0")
        self.sign()
        result = self.verify()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("version 0.1.0", result.stdout.decode())

    def test_core_compat_schema(self):
        doc = {"schema": 1, "latest": "0.2.0", "protocol": ["fidenne-core.1"],
               "min_app": "0.2.0", "min_supported_core": "0.1.0",
               "files": {"amd64": {"image": "fidenne-core-0.2.0-amd64.oci.tar.gz",
                                    "sha256": "0" * 64}}}
        raw = json.dumps(doc, indent=2, sort_keys=True).encode()
        self.assertLessEqual(len(raw), 64 * 1024)
        parsed = json.loads(raw)
        self.assertEqual(parsed["schema"], 1)
        for key in ("latest", "protocol", "min_app", "min_supported_core", "files"):
            self.assertIn(key, parsed)
        self.assertEqual(parsed["protocol"], ["fidenne-core.1"])
        self.assertIn("amd64", parsed["files"])

    def test_sha256sums_deterministic_two_arch(self):
        first = sha256sums_for(self.dist)
        second = sha256sums_for(self.dist)
        self.assertEqual(first, second)
        self.assertIn(b"fidenne-core-0.2.0-linux-amd64.tar.gz", first)
        (self.dist / "BUILDINFO-arm64").write_text("version=0.2.0\narch=arm64\n")
        merged = sha256sums_for(self.dist)
        self.assertIn(b"BUILDINFO-arm64", merged)
        self.assertIn(b"fidenne-core-0.2.0-linux-amd64.tar.gz", merged)
        self.assertEqual(merged, sha256sums_for(self.dist))


class SbomImage(unittest.TestCase):
    def run_sbom(self, list_path):
        return subprocess.run([sys.executable, "-I", str(TOOLS / "sbom.py"),
                               "--image", str(list_path)],
                              capture_output=True, timeout=30)

    def test_known_packages_succeed(self):
        with tempfile.TemporaryDirectory() as tmp:
            list_path = Path(tmp) / "pkgs.tsv"
            list_path.write_text("libc6\t2.39-0\nlibsqlite3-0\t3.45.1-1\n")
            result = self.run_sbom(list_path)
            self.assertEqual(result.returncode, 0, result.stderr)
            doc = json.loads(result.stdout)
            self.assertEqual(doc["spdxVersion"], "SPDX-2.3")
            names = {p["name"] for p in doc["packages"]}
            server = next(p for p in doc["packages"] if p["name"] == "fidenne-core")
            self.assertEqual(server["licenseDeclared"], "GPL-3.0-only")
            self.assertEqual(server["licenseConcluded"], "GPL-3.0-only")
            self.assertIn("Apache-2.0", server["licenseComments"])
            self.assertIn("libc6", names)
            self.assertIn("libsqlite3-0", names)

    def test_three_column_known_package_succeeds(self):
        with tempfile.TemporaryDirectory() as tmp:
            list_path = Path(tmp) / "pkgs.tsv"
            list_path.write_text("libc6\t2.39-0\tLGPL-2.1-or-later\n")
            self.assertEqual(self.run_sbom(list_path).returncode, 0)

    def test_unknown_license_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            list_path = Path(tmp) / "pkgs.tsv"
            list_path.write_text("totally-unknown-pkg\t1.0\n")
            self.assertNotEqual(self.run_sbom(list_path).returncode, 0)


class BundleScript(unittest.TestCase):
    def test_empty_digests_exit_65(self):
        if not BASH:
            self.skipTest("bash not found")
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            (repo / "tools/release").mkdir(parents=True)
            shutil.copy(TOOLS / "bundle.sh", repo / "tools/release/bundle.sh")
            (repo / "tools/release/core-release.json").write_text(json.dumps({
                "schema": 1, "base_image": "ubuntu:24.04",
                "base_digest": {"amd64": "", "arm64": ""},
                "apt_snapshot": "", "arches": ["amd64", "arm64"]}))
            env = os.environ.copy()
            if shutil.which("git"):
                subprocess.run(["git", "init", "-q", str(repo)], check=True)
                subprocess.run(["git", "-C", str(repo), "config", "user.email", "test@example.invalid"],
                               check=True)
                subprocess.run(["git", "-C", str(repo), "config", "user.name", "test"], check=True)
                subprocess.run(["git", "-C", str(repo), "add", "."], check=True)
                subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "init"], check=True)
            else:
                fake_bin = Path(tmp) / "bin"
                fake_bin.mkdir()
                fake_git = fake_bin / "git"
                fake_git.write_text("#!/bin/sh\nexit 0\n")
                fake_git.chmod(0o755)
                env["PATH"] = str(fake_bin) + os.pathsep + env.get("PATH", "")
            result = subprocess.run(
                [BASH, bash_path(repo / "tools/release/bundle.sh"), "--out",
                 bash_path(Path(tmp) / "out"), "--arch", "amd64"],
                capture_output=True, timeout=30, env=env)
            self.assertEqual(result.returncode, 65, result.stderr)
            self.assertIn("base digest missing", result.stderr.decode(errors="ignore"))

    def test_dirty_tree_refused(self):
        if not BASH:
            self.skipTest("bash not found")
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            (repo / "tools/release").mkdir(parents=True)
            shutil.copy(TOOLS / "bundle.sh", repo / "tools/release/bundle.sh")
            (repo / "tools/release/core-release.json").write_text("{}")
            env = os.environ.copy()
            if shutil.which("git"):
                subprocess.run(["git", "init", "-q", str(repo)], check=True)
                subprocess.run(["git", "-C", str(repo), "config", "user.email", "test@example.invalid"],
                               check=True)
                subprocess.run(["git", "-C", str(repo), "config", "user.name", "test"], check=True)
                subprocess.run(["git", "-C", str(repo), "add", "."], check=True)
                subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "init"], check=True)
                (repo / "tools/release/core-release.json").write_text('{"schema": 1}')
            else:
                fake_bin = Path(tmp) / "bin"
                fake_bin.mkdir()
                fake_git = fake_bin / "git"
                fake_git.write_text("#!/bin/sh\necho ' M tools/release/core-release.json'\n")
                fake_git.chmod(0o755)
                env["PATH"] = str(fake_bin) + os.pathsep + env.get("PATH", "")
            result = subprocess.run(
                [BASH, bash_path(repo / "tools/release/bundle.sh"), "--out",
                 bash_path(Path(tmp) / "out"), "--arch", "amd64"],
                capture_output=True, timeout=30, env=env)
            self.assertEqual(result.returncode, 1, result.stderr)


@unittest.skipUnless(BASH, "bash not found")
class MockBundle(unittest.TestCase):
    # Local fixtures only, no git repo or Docker daemon.

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.out = self.root / "out"
        self.tools = self.root / "tools/release"
        self.tools.mkdir(parents=True)
        for name in ("components.json", "sbom.py", "bundle.sh"):
            # Use LF even on a CRLF checkout.
            (self.tools / name).write_bytes((TOOLS / name).read_text(encoding="utf-8").encode())
        for name in ("docker/compose.yaml", "packaging/nas/template.xml", "README.md",
                     "LICENSE", "NOTICE", "THIRD_PARTY_NOTICES.md", "LICENSING.md", "CONTRIBUTING.md",
                     "LICENSES/Apache-2.0.txt", "LICENSES/GPL-3.0-only.txt"):
            file = self.root / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(b"template")
        self.pins = {"base_image": "ubuntu:24.04", "base_digest": {
            arch: "sha256:" + "a" * 64 for arch in ("amd64", "arm64")}}

        def stub(name, body):
            file = self.root / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(("#!/usr/bin/env bash\nset -eo pipefail\n" + body + "\n").encode())
            file.chmod(0o755)

        stub("bin/git", r'''
            case "$3" in
              status) echo "$DIRTY" ;;
              rev-parse)
                if [[ "${!#}" == 'old^{commit}' ]]; then echo "$OLD"; else echo "$HEAD_ID"; fi ;;
              archive)
                [[ $4 == "$HEAD_ID" ]] || exit 2
                tar -C "$2" -cf - tools packaging docker README.md LICENSE NOTICE LICENSING.md CONTRIBUTING.md THIRD_PARTY_NOTICES.md LICENSES ;;
              *) exit 2 ;;
            esac
        ''')
        stub("bin/python3", r'''"$TEST_PY" -I -B "$@" | tr -d '\r' ''')
        stub("tools/release/repro-build.sh", r'''
            mkdir -p "$4"
            if [[ $CHANGE_CHECKOUT == 1 ]]; then
                echo changed > "$TEST_BIN/../README.md"
            fi
            printf 'commit=%s\nversion=0.2.0\narch=%s\n' "$2" "$REPRO_ARCH" > "$4/BUILDINFO"
            echo binary > "$4/fidenne-core-0.2.0-linux-$REPRO_ARCH.tar.gz"
            echo "$REPRO_ARCH" > "$4/fidenne-core-0.2.0.spdx.json"
        ''')
        stub("packaging/deb/build-deb.sh", r'''
            deb=$2
            if [[ -d $deb ]]; then deb="$deb/fidenne-core_0.2.0_$REPRO_ARCH.deb"; fi
            echo "dpkg-deb: building package in '$deb'"
            echo package > "$deb"
            echo "$deb"
        ''')
        stub("bin/dpkg-deb", r'''
            case "$3" in
              Architecture) echo "$DEB_ARCH" ;;
              Version) echo 0.2.0 ;;
              *) exit 2 ;;
            esac
        ''')
        stub("docker/build-image.sh", '[[ $LEGACY == 1 ]]')
        stub("bin/docker", r'''
            if [[ $LEGACY == 1 ]]; then
                case "$1" in
                  buildx) exit 1 ;;
                  save) cat "$TEST_OCI" ;;
                  run) printf 'install ok installed\tlibc6\t2.39\ndeinstall ok config-files\tremoved\t1\n' ;;
                  *) exit 2 ;;
                esac
                exit 0
            fi
            [[ $1 == buildx ]] || exit 2
            [[ $2 != version ]] || exit 0
            [[ $2 == build ]] || exit 2
            [[ $(cat "${!#}/README.md") == template ]] || exit 2
            for arg in "$@"; do
                case "$arg" in
                  type=oci,dest=*) cp "$TEST_OCI" "${arg#type=oci,dest=}"; exit 0 ;;
                esac
            done
            exit 2
        ''')

    def bundle(self, arch="amd64", ref="HEAD", **settings):
        (self.tools / "core-release.json").write_text(json.dumps(self.pins))
        env = dict(os.environ, TEST_BIN=bash_path(self.root / "bin"),
                   TEST_PY=bash_path(sys.executable), TEST_OCI=bash_path(self.root / "oci.tar"),
                   HEAD_ID="1" * 40, OLD="2" * 40, TMPDIR=bash_path(self.root),
                   REPRO_ARCH=arch, DEB_ARCH=arch, DIRTY="", LEGACY="", CHANGE_CHECKOUT="")
        env.update(settings)
        return subprocess.run(
            [BASH, "-c", 'export PATH="$TEST_BIN:/usr/bin:/bin"; source "$0"',
             bash_path(self.tools / "bundle.sh"), "--out", bash_path(self.out),
             "--arch", arch, "--ref", ref], capture_output=True, timeout=30, env=env)

    def image(self, arch, status_path="./var/lib/dpkg/status", old_fault=None):
        def add(tf, name, body):
            entry = tarfile.TarInfo(name)
            entry.size = len(body)
            tf.addfile(entry, io.BytesIO(body))

        with tarfile.open(self.root / "oci.tar", "w") as outer:
            def blob(body, fault=None):
                digest = hashlib.sha256(body).hexdigest()
                if fault == "corrupt":
                    body = b"!" + body[1:]
                if fault != "missing":
                    add(outer, "blobs/sha256/" + digest, body)
                return {"digest": "sha256:" + digest, "size": len(body)}

            def layer(path, body, fault=None):
                stream = io.BytesIO()
                with tarfile.open(fileobj=stream, mode="w:gz") as tf:
                    add(tf, path, body)
                return blob(stream.getvalue(), fault)

            old = layer("var/lib/dpkg/status",
                        b"Package: old-package\nStatus: install ok installed\nVersion: 1\n", old_fault)
            new = layer(status_path, b"Package: libc6\nStatus: install ok installed\n"
                        b"Description: runtime\n Version: ignored\nVersion: 2.39\n\n"
                        b"Package: removed\nVersion: 1\nStatus: deinstall ok config-files\n\n"
                        b"Package: libsqlite3-0\nVersion: 3.45\nStatus: install ok installed")
            config = blob(json.dumps({"architecture": arch, "os": "linux"}).encode())
            manifest = blob(json.dumps({"config": config, "layers": [old, new]}).encode())
            add(outer, "index.json", json.dumps({"manifests": [manifest]}).encode())
            return manifest["digest"]

    def test_empty_digests_exit_65(self):
        self.pins["base_digest"] = {}
        result = self.bundle()
        self.assertEqual(result.returncode, 65, result.stderr)
        self.assertIn(b"base digest missing", result.stderr)

    def test_dirty_tree_refused(self):
        result = self.bundle(DIRTY=" M tools/release/core-release.json")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn(b"working tree is dirty", result.stderr)

    def test_deb_architecture_refused(self):
        result = self.bundle(DEB_ARCH="arm64")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"deb architecture mismatch", result.stderr)

    def test_other_ref_refused_before_build(self):
        self.image("amd64")
        result = self.bundle(ref="old")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"--ref must match HEAD", result.stderr)
        self.assertNotIn(b"== repro build", result.stdout)

    def test_docker_and_templates_use_pinned_source(self):
        self.image("amd64")
        result = self.bundle(ref="same-commit-tag", CHANGE_CHECKOUT="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.root / "README.md").read_text().strip(), "changed")
        for name in ("README.md", "LICENSE", "NOTICE", "THIRD_PARTY_NOTICES.md", "LICENSING.md",
                     "CONTRIBUTING.md", "LICENSES/Apache-2.0.txt", "LICENSES/GPL-3.0-only.txt"):
            self.assertEqual((self.out / "templates" / name).read_bytes(), b"template")

    def test_missing_old_layer_refused(self):
        self.image("amd64", old_fault="missing")
        result = self.bundle()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"blobs/sha256/", result.stderr)
        self.assertFalse((self.out / "SHA256SUMS").exists())

    def test_corrupt_old_layer_refused(self):
        self.image("amd64", old_fault="corrupt")
        result = self.bundle()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"OCI blob digest mismatch", result.stderr)
        self.assertFalse((self.out / "SHA256SUMS").exists())

    def test_wrong_manifest_digest_refused(self):
        self.image("amd64")
        archive = self.root / "oci.tar"
        archive.write_bytes(archive.read_bytes().replace(b'"layers":', b'"broken":'))
        result = self.bundle()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"OCI blob digest mismatch", result.stderr)

    def test_classic_docker_save_has_no_manifest_digest(self):
        with tarfile.open(self.root / "oci.tar", "w") as tf:
            body = json.dumps([{"Config": "a" * 64 + ".json"}]).encode()
            entry = tarfile.TarInfo("manifest.json")
            entry.size = len(body)
            tf.addfile(entry, io.BytesIO(body))
        result = self.bundle(LEGACY="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"push unavailable", result.stderr)
        self.assertNotIn("digest=", (self.out / "BUILDINFO-amd64").read_text())
        image = self.out / "fidenne-core-0.2.0-amd64.spdx.json"
        self.assertEqual([p["name"] for p in json.loads(image.read_text())["packages"]], ["fidenne-core", "libc6"])

    def test_architecture_mismatch_refused(self):
        result = self.bundle(REPRO_ARCH="arm64")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"architecture mismatch", result.stderr)

    def test_wrong_image_refused(self):
        self.image("arm64")
        result = self.bundle()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"architecture mismatch", result.stderr)

    def test_deleted_status_invalidates_previous_layer(self):
        self.image("amd64", "var/lib/dpkg/.wh.status")
        result = self.bundle()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"no dpkg packages", result.stderr)

    def test_both_architectures(self):
        for arch in ("amd64", "arm64"):
            digest = self.image(arch)
            result = self.bundle(arch)
            self.assertEqual(result.returncode, 0, result.stderr)
            build = (self.out / f"BUILDINFO-{arch}").read_text().splitlines()
            self.assertIn("commit=" + "1" * 40, build)
            self.assertIn("image_digest=" + digest, build)
            self.assertEqual((self.out / "SHA256SUMS").read_bytes(), sha256sums_for(self.out))
        files = json.loads((self.out / "core-compat.json").read_text())["files"]
        for arch in ("amd64", "arm64"):
            self.assertTrue((self.out / f"fidenne-core_0.2.0_{arch}.deb").is_file())
            binary = self.out / f"fidenne-core-0.2.0-linux-{arch}.spdx.json"
            self.assertEqual(binary.read_text().strip(), arch)
            image = self.out / f"fidenne-core-0.2.0-{arch}.spdx.json"
            pkgs = json.loads(image.read_text())["packages"]
            self.assertEqual([(p["name"], p["versionInfo"]) for p in pkgs],
                             [("fidenne-core", "0.2.0"), ("libc6", "2.39"), ("libsqlite3-0", "3.45")])
            archive = self.out / files[arch]["image"]
            self.assertEqual(files[arch]["sha256"], hashlib.sha256(archive.read_bytes()).hexdigest())
        self.assertFalse((self.out / "templates/nas/nas").exists())


if __name__ == "__main__":
    unittest.main()
