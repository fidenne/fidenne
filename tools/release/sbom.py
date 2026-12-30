#!/usr/bin/env python3
"""SPDX 2.3 software bill of materials for a FIDENNE Core release (FR-SEC-06).

  sbom.py --list-packages <bin>...      print "dpkg-name=version" of every shared
                                        library the binaries load, plus the build tools
  sbom.py --repo R --commit C --version V [--tarball T] <bin>...
                                        print the SPDX JSON document

Bundled components come from tools/release/components.json. System libraries
are found with ldd and mapped to Debian/Ubuntu packages with dpkg. The output
only depends on its inputs (timestamp = SOURCE_DATE_EPOCH, namespace from the
commit), so two reproducible builds give the same SBOM.
Standard library only.
"""
import hashlib, json, os, platform, re, subprocess, sys, datetime
from pathlib import Path

SERVER_LICENSE = "GPL-3.0-only"
SERVER_TERMS = {
    "licenseConcluded": SERVER_LICENSE, "licenseDeclared": SERVER_LICENSE,
    "licenseComments": ("Combined Core server. Original Apache-2.0 portions and third-party "
                        "components retain their terms. See LICENSING.md and NOTICE."),
}

BUILD_TOOLS = ["gcc", "g++", "cpp", "binutils", "cmake", "make", "libc6-dev", "pkg-config",
               "libssl-dev", "libsqlite3-dev", "zlib1g-dev", "libflac-dev", "libopus-dev",
               "libogg-dev", "libopusenc-dev"]

def run(*a):
    try:
        return subprocess.run(a, capture_output=True, text=True, check=False).stdout
    except OSError:
        return ""

def shared_libs(bins):
    libs = set()
    for b in bins:
        for line in run("ldd", b).splitlines():
            m = re.search(r"=>\s+(/\S+)", line) or re.match(r"\s*(/\S+)\s+\(", line)
            if m:
                libs.add(os.path.realpath(m.group(1)))
    return sorted(libs)

def dpkg_owner(path):
    for p in (path, path.replace("/usr/lib/", "/lib/", 1), path.replace("/lib/", "/usr/lib/", 1)):
        out = run("dpkg", "-S", p)
        if out and ":" in out:
            return out.split(":", 1)[0].strip()
    return None

def dpkg_version(pkg):
    v = run("dpkg-query", "-W", "-f=${Version}", pkg).strip()
    return v or None

def runtime_packages(bins):
    pkgs = {}
    for lib in shared_libs(bins):
        p = dpkg_owner(lib)
        if p:
            pkgs[p.split(":")[0]] = (dpkg_version(p) or "unknown", lib)
    return dict(sorted(pkgs.items()))

def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()

def tree_sha256(root, rel):
    p = os.path.join(root, rel)
    files = [p] if os.path.isfile(p) else sorted(
        os.path.join(d, f) for d, _, fs in os.walk(p) for f in fs)
    h = hashlib.sha256()
    for f in files:
        h.update(os.path.relpath(f, root).encode() + b"\0" + sha256(f).encode() + b"\n")
    return h.hexdigest()

def spdx_id(s):
    return "SPDXRef-" + re.sub(r"[^A-Za-z0-9.-]", "-", s)

def license_for(pkg, table):
    for prefix, lic in table.items():
        if pkg == prefix or pkg.startswith(prefix):
            return lic
    return "NOASSERTION"

def load_components(opts):
    if opts.get("repo"):
        p = Path(opts["repo"]) / "tools/release/components.json"
    else:
        p = Path(__file__).resolve().parent / "components.json"
    try:
        return json.load(open(p))
    except OSError as e:
        print(f"sbom: cannot read components file {p}: {e}", file=sys.stderr)
        return None


def image_sbom(list_file, opts):
    """SPDX 2.3 for an image, from a dpkg-query output file (offline).

    Lines are `Package\\tVersion` or `Package\\tVersion\\tLicense`. A
    package with no explicit license must be in the components.json
    license map; any package whose license is unknown fails the run.
    """
    comp = load_components(opts)
    if comp is None:
        return 1
    try:
        text = Path(list_file).read_text(errors="strict")
    except OSError as e:
        print(f"sbom: cannot read image package list {list_file}: {e}", file=sys.stderr)
        return 1
    table = comp.get("system_licenses", {})
    packages = {}
    for raw in text.splitlines():
        if not raw.strip():
            continue
        fields = raw.split("\t")
        if len(fields) not in (2, 3) or not fields[0].strip() or not fields[1].strip():
            print(f"sbom: malformed image package line: {raw!r}", file=sys.stderr)
            return 1
        name, version = fields[0].strip(), fields[1].strip()
        if name in packages:
            print(f"sbom: duplicate image package: {name}", file=sys.stderr)
            return 1
        lic = fields[2].strip() if len(fields) == 3 else ""
        if not lic:
            lic = license_for(name, table)
        if not lic or lic == "NOASSERTION":
            print(f"sbom: unknown license for image package: {name}", file=sys.stderr)
            return 1
        packages[name] = (version, lic)
    if not packages:
        print("sbom: no image packages in list", file=sys.stderr)
        return 1
    sde = int(os.environ.get("SOURCE_DATE_EPOCH", "0"))
    created = datetime.datetime.fromtimestamp(sde, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    arch = opts.get("arch") or run("dpkg", "--print-architecture").strip() or platform.machine()
    version = opts.get("version") or "image"
    # Docker copies the server directly, outside the dpkg database.
    top = spdx_id("fidenne-core")
    pkgs = [{"SPDXID": top, "name": "fidenne-core", "versionInfo": version,
             "downloadLocation": "NOASSERTION", "filesAnalyzed": False,
             "copyrightText": "NOASSERTION", **SERVER_TERMS}]
    rels = [{"spdxElementId": "SPDXRef-DOCUMENT", "relationshipType": "DESCRIBES",
             "relatedSpdxElement": top}]
    for name in sorted(packages):
        v, lic = packages[name]
        pid = spdx_id("deb-" + name)
        pkgs.append({"SPDXID": pid, "name": name, "versionInfo": v,
                     "downloadLocation": "NOASSERTION", "licenseConcluded": lic,
                     "licenseDeclared": lic, "copyrightText": "NOASSERTION",
                     "filesAnalyzed": False,
                     "externalRefs": [{"referenceCategory": "PACKAGE-MANAGER", "referenceType": "purl",
                                       "referenceLocator": f"pkg:deb/ubuntu/{name}@{v}?arch={arch}"}]})
        rels.append({"spdxElementId": "SPDXRef-DOCUMENT", "relationshipType": "DESCRIBES",
                     "relatedSpdxElement": pid})
    doc = {
        "spdxVersion": "SPDX-2.3", "dataLicense": "CC0-1.0", "SPDXID": "SPDXRef-DOCUMENT",
        "name": f"fidenne-core-{version}-{arch}-image",
        "documentNamespace": f"https://spdx.org/spdxdocs/fidenne-core-{version}-{arch}-image-{sde}",
        "creationInfo": {"created": created, "creators": ["Tool: fidenne-core tools/release/sbom.py"]},
        "packages": pkgs, "files": [], "relationships": rels,
    }
    print(json.dumps(doc, indent=2, sort_keys=True))
    return 0


def main():
    argv = sys.argv[1:]
    if "--image" in argv:
        idx = argv.index("--image")
        if idx + 1 >= len(argv):
            print("sbom: --image requires a file", file=sys.stderr)
            return 1
        opts = {}
        rest = argv[:idx] + argv[idx + 2:]
        i = 0
        while i < len(rest):
            if rest[i].startswith("--") and i + 1 < len(rest):
                opts[rest[i][2:]] = rest[i + 1]; i += 2
            else:
                print(f"sbom: unexpected argument in --image mode: {rest[i]}", file=sys.stderr)
                return 1
        return image_sbom(argv[idx + 1], opts)
    if argv and argv[0] == "--list-packages":
        bins = argv[1:]
        for p, (v, _) in runtime_packages(bins).items():
            print(f"{p}={v}")
        for p in BUILD_TOOLS:
            v = dpkg_version(p)
            if v:
                print(f"{p}={v} (build)")
        return 0
    opts, bins = {}, []
    i = 0
    while i < len(argv):
        if argv[i].startswith("--"):
            opts[argv[i][2:]] = argv[i + 1]; i += 2
        else:
            bins.append(argv[i]); i += 1
    repo, commit, version = opts["repo"], opts["commit"], opts["version"]
    comp = json.load(open(os.path.join(repo, "tools/release/components.json")))
    sde = int(os.environ.get("SOURCE_DATE_EPOCH", "0"))
    created = datetime.datetime.fromtimestamp(sde, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    arch = run("dpkg", "--print-architecture").strip() or platform.machine()
    distro = "ubuntu"
    top = spdx_id("fidenne-core")
    pkgs = [{
        "SPDXID": top, "name": "fidenne-core", "versionInfo": version,
        "supplier": "Organization: FIDENNE", "downloadLocation": "NOASSERTION",
        **SERVER_TERMS,
        "copyrightText": "NOASSERTION", "filesAnalyzed": False,
        "sourceInfo": f"git commit {commit}",
        "externalRefs": [{"referenceCategory": "PACKAGE-MANAGER", "referenceType": "purl",
                          "referenceLocator": f"pkg:generic/fidenne-core@{version}?vcs_url=git%2Bcommit%3A{commit}"}],
    }]
    if opts.get("tarball"):
        pkgs[0]["packageFileName"] = os.path.basename(opts["tarball"])
        pkgs[0]["checksums"] = [{"algorithm": "SHA256", "checksumValue": sha256(opts["tarball"])}]
    files, rels = [], [{"spdxElementId": "SPDXRef-DOCUMENT", "relationshipType": "DESCRIBES", "relatedSpdxElement": top}]
    for b in bins:
        fid = spdx_id("File-" + os.path.basename(b))
        files.append({"SPDXID": fid, "fileName": "./bin/" + os.path.basename(b),
                      "checksums": [{"algorithm": "SHA256", "checksumValue": sha256(b)}],
                      "licenseConcluded": SERVER_LICENSE, "copyrightText": "NOASSERTION"})
        rels.append({"spdxElementId": top, "relationshipType": "CONTAINS", "relatedSpdxElement": fid})
    for c in comp["bundled"]:
        pid = spdx_id(c["name"])
        pkgs.append({"SPDXID": pid, "name": c["name"], "versionInfo": c["version"],
                     "downloadLocation": c["url"], "licenseConcluded": c["license"],
                     "licenseDeclared": c["license"], "copyrightText": "NOASSERTION", "filesAnalyzed": False,
                     "checksums": [{"algorithm": "SHA256", "checksumValue": tree_sha256(repo, c["path"])}],
                     "comment": f"bundled source under {c['path']}, compiled into the binaries"})
        rels.append({"spdxElementId": top, "relationshipType": "STATIC_LINK", "relatedSpdxElement": pid})
    for p, (v, lib) in runtime_packages(bins).items():
        pid = spdx_id("deb-" + p)
        lic = license_for(p, comp["system_licenses"])
        pkgs.append({"SPDXID": pid, "name": p, "versionInfo": v, "downloadLocation": "NOASSERTION",
                     "licenseConcluded": lic, "licenseDeclared": lic, "copyrightText": "NOASSERTION",
                     "filesAnalyzed": False, "comment": f"system shared library {os.path.basename(lib)}, not shipped in the tarball",
                     "externalRefs": [{"referenceCategory": "PACKAGE-MANAGER", "referenceType": "purl",
                                       "referenceLocator": f"pkg:deb/{distro}/{p}@{v}?arch={arch}"}]})
        rels.append({"spdxElementId": top, "relationshipType": "DYNAMIC_LINK", "relatedSpdxElement": pid})
    doc = {
        "spdxVersion": "SPDX-2.3", "dataLicense": "CC0-1.0", "SPDXID": "SPDXRef-DOCUMENT",
        "name": f"fidenne-core-{version}-linux-{arch}",
        "documentNamespace": f"https://spdx.org/spdxdocs/fidenne-core-{version}-{arch}-{commit}",
        "creationInfo": {"created": created, "creators": ["Tool: fidenne-core tools/release/sbom.py"]},
        "packages": pkgs, "files": files, "relationships": rels,
    }
    print(json.dumps(doc, indent=2, sort_keys=True))
    return 0

if __name__ == "__main__":
    sys.exit(main())
