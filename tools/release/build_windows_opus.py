# SPDX-License-Identifier: Apache-2.0
"""Build a private Opus 1.6.1 archive from the offline Windows vcpkg cache."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tarfile


SOURCE_SHA512 = (
    "b9a504f8576c977df57caee808412ab95e7424e9a64e3dd4045f05616c3ed587"
    "06bc3549195b61e25721e299547509d15206d246d96f1a307b82562b703b412c"
)
# Port order, patch SHA-256 and expected postimages from the reviewed tree.
PATCHES = (
    ("fix-pkgconfig-version.patch",
     "b1998186940daff04e5c332fbb7f27f756cf5c2227f6e8c3f37f2fb2e8222286",
     "cmake/OpusPackageVersion.cmake",
     "25993b98b8840a675d137c6a3abfe0d13ff01a5fcd23d9937378cd468508b8cf"),
    ("fix-arm64-windows-compile.diff",
     "72368e7aabe3c7db58ee294ac6dabc37aa3072a43c31ab4c1f613bea3d9c4b61",
     "CMakeLists.txt",
     "c4c6a89b3d05cc76a4cae7657ca22bc07d4dfec8629611c00936e937c29b949e"),
)


def compile_c(compiler, args):
    # Ninja normally passes an absolute source name to cl. Keep __FILE__
    # relative without touching CELT_FATAL, include paths or debug symbols.
    root = Path.cwd().parent / "opus-1.6.1"
    if Path(compiler).name.lower() != "cl.exe":
        raise SystemExit("Expected MSVC cl.exe")
    if "CMakeScratch" in Path.cwd().parts or "CMakeTmp" in Path.cwd().parts:
        return subprocess.call([compiler, *args])  # CMake toolchain probes
    inputs = [i for i, arg in enumerate(args) if arg.lower().endswith(".c")]
    if len(inputs) != 1:
        raise SystemExit("Expected one MSVC C source")
    index = inputs[0]
    source = Path(args[index]).resolve(strict=True)
    if not source.is_relative_to(root):
        raise SystemExit("Unexpected Opus source")
    args[index] = os.path.relpath(source)
    return subprocess.call([compiler, *args])


def prepare(cache, output):
    archive = cache / "downloads/xiph-opus-v1.6.1.tar.gz"
    with archive.open("rb") as stream:
        if hashlib.file_digest(stream, "sha512").hexdigest() != SOURCE_SHA512:
            raise SystemExit("Unexpected Opus source archive")
        stream.seek(0)
        output.mkdir()
        with tarfile.open(fileobj=stream, mode="r:gz") as package:
            package.extractall(output, filter="data")
    src = output / "opus-1.6.1"
    for patch, expected, target, postimage in PATCHES:
        data = (cache / "ports/opus" / patch).read_bytes().replace(b"\r\n", b"\n")
        if hashlib.sha256(data).hexdigest() != expected:
            raise SystemExit("Unexpected Opus patch")
        # Match the LF postimages in the port even with Git for Windows defaults.
        subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--no-index", "-"],
                       cwd=src, input=data, check=True)
        if hashlib.sha256((src / target).read_bytes()).hexdigest() != postimage:
            raise SystemExit("Unexpected patched Opus source")
    return src


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vcpkg", type=Path)
    parser.add_argument("output", type=Path, help="new directory outside vcpkg")
    args = parser.parse_args()
    cache = args.vcpkg.resolve(strict=True)
    output = args.output.resolve()
    if sys.platform != "win32" or output.is_relative_to(cache) or output.exists():
        raise SystemExit("Use Windows and a new directory outside the cache")
    src = prepare(cache, output)
    build = output / "build"
    launcher = ";".join([sys.executable, "-I", "-B", str(Path(__file__).resolve()), "--compile"])
    subprocess.run([
        "cmake", "-S", src, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_C_COMPILER_LAUNCHER:STRING=" + launcher,
        "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL",
        "-DCMAKE_C_FLAGS:STRING=/nologo /DWIN32 /D_WINDOWS /utf-8 /MP",
        "-DCMAKE_C_FLAGS_RELEASE:STRING=/O2 /Oi /Gy /DNDEBUG /Z7",
        "-DPACKAGE_VERSION=1.6.1", "-DBUILD_SHARED_LIBS=OFF", "-DAVX2_SUPPORTED=OFF",
        "-DOPUS_BUILD_SHARED_LIBRARY=OFF", "-DOPUS_STATIC_RUNTIME=OFF",
        "-DOPUS_HARDENING=ON", "-DOPUS_STACK_PROTECTOR=ON",
        "-DOPUS_INSTALL_CMAKE_CONFIG_MODULE=ON", "-DOPUS_INSTALL_PKG_CONFIG_MODULE=ON",
        "-DOPUS_BUILD_PROGRAMS=OFF", "-DOPUS_BUILD_TESTING=OFF",
    ], check=True)
    subprocess.run(["cmake", "--build", build, "--target", "opus", "--parallel", "2"], check=True)
    with (build / "opus.lib").open("rb") as lib:
        print("opus.lib SHA256", hashlib.file_digest(lib, "sha256").hexdigest())


if __name__ == "__main__":
    if sys.argv[1:2] == ["--compile"]:
        sys.exit(compile_c(sys.argv[2], sys.argv[3:]))
    main()
