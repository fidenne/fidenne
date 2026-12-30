# SPDX-License-Identifier: Apache-2.0
"""Verify or reproduce the 16 synthetic probe regression inputs.

Run python tests/fuzz/probe_seeds.py to check committed files without FFmpeg.
Run python tests/fuzz/probe_seeds.py --reproduce to regenerate independently
and compare with both the pinned manifest and the checked-in test files.
No external recordings, image files, personal metadata or network are used.
Reference encoder: FFmpeg 9.1 full_build (gyan.dev, Windows x64). Different
encoders may produce different bytes. Refuse drift instead of updating pins.
Each full synthetic stream is truncated to the first 8192 bytes for the
parser. The two malformed inputs are a 10-byte FLAC metadata fragment and a
truncated DSF with a fixed DSD silence pattern. These are not playback files.
"""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE / "corpus" / "probe"
ENCODER = "3ab4a9c404504ebff6662d6a48661db952f88ee7fb7d5949a711cad7a763b2cf"
LIMIT = 8192


def sha(data):
    return hashlib.sha256(data).hexdigest()


def create(directory):
    exe = shutil.which("ffmpeg")
    if not exe or sha(Path(exe).read_bytes()) != ENCODER:
        raise SystemExit("Reference FFmpeg 9.1 executable required for reproduction")
    base = [exe, "-nostdin", "-v", "error", "-n", "-filter_threads", "1",
            "-cpuflags", "0", "-fflags", "+bitexact", "-f", "lavfi"]

    def run(*args):
        subprocess.run([*base, *args], cwd=directory, check=True, timeout=45,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                       creationflags=getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0))

    run("-i", "testsrc2=size=128x128:rate=1", "-frames:v", "1",
        "-threads", "1", "-flags:v", "+bitexact", "pattern.jpg")
    generated = {}

    def tone(name, codec, *, rate=44100, hz=440, length=12, channels=2,
             picture=False, title=None, options=()):
        args = ["-i", f"sine=frequency={hz}:sample_rate={rate}:duration={length}"]
        if picture:
            args += ["-i", "pattern.jpg", "-map", "0:a", "-map", "1:v",
                     "-c:v", "copy", "-disposition:v", "attached_pic"]
        args += ["-threads", "1", "-flags:a", "+bitexact", "-fflags", "+bitexact",
                 "-ac", str(channels), "-c:a", codec, *options,
                 "-metadata", "artist=Generated sine fixture",
                 "-metadata", "title=" + (title or name.split(".")[0]), name]
        run(*args)
        with (directory / name).open("rb") as f:
            data = f.read(LIMIT)
        if len(data) != LIMIT:
            raise ValueError(name)
        generated[name] = data

    tone("Album_A_01_Sine_One.flac", "flac", options=("-sample_fmt", "s16"))
    tone("Album_A_02_Sine_Two.flac", "flac", picture=True)
    tone("Album_A_03_Hi_Res.flac", "flac", rate=96000, hz=330, length=10,
         options=("-sample_fmt", "s32"))
    tone("Album_B_aac.m4a", "aac", options=("-b:a", "128k"))
    tone("Album_B_aiff.aiff", "pcm_s24be", options=("-write_id3v2", "1"))
    tone("Album_B_alac.m4a", "alac")
    tone("Album_B_cbr.mp3", "libmp3lame", picture=True,
         options=("-b:a", "192k", "-id3v2_version", "3"))
    tone("Album_B_vbr.mp3", "libmp3lame", channels=1, options=("-q:a", "4"))
    tone("Album_B_wave.wav", "pcm_s16le")
    tone("Edge_float.wav", "pcm_f32le")
    tone("Edge_long.wav", "pcm_s24le", rate=96000, hz=500, length=60)
    tone("Edge_lowrate.flac", "flac", rate=22050, channels=1, length=5)
    tone("Edge_sixch.flac", "flac", rate=48000, channels=6, length=5,
         options=("-af", "pan=5.1|c0=c0|c1=c0|c2=c0|c3=c0|c4=c0|c5=c0"))
    tone("xx_xxxx.flac", "flac", title="\ud569\uc131 \uc2e0\ud638")
    generated["Edge_broken.flac"] = b"fLaC\x00\x00\x00\x22\x12\x00"
    fmt = struct.pack("<4sQIIIIIIQII", b"fmt ", 52, 1, 0, 2, 2,
                      2822400, 1, 2822400 * 2, 4096, 0)
    size = 12 + 8192
    header = struct.pack("<4sQQQ", b"DSD ", 28, 28 + 52 + size, 0)
    body = struct.pack("<4sQ", b"data", size) + b"\x69" * 8192
    generated["Edge_dsd.dsf"] = (header + fmt + body)[:LIMIT]
    return generated


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reproduce", action="store_true")
    args = parser.parse_args()
    expected = {}
    for line in (HERE / "probe_seeds.sha256").read_text(encoding="ascii").splitlines():
        digest, name = line.split("  ")
        if not name or name in expected or name != Path(name).name or "/" in name or "\\" in name:
            raise SystemExit("Invalid manifest")
        expected[name] = digest
    found = {p.name for p in ROOT.iterdir()}
    if len(expected) != 16 or set(expected) != found:
        raise SystemExit("Probe input set changed")
    bad = set()
    for name in expected:
        p = ROOT / name
        size = 10 if name == "Edge_broken.flac" else LIMIT
        if p.is_symlink() or not p.is_file() or p.stat().st_size != size or sha(p.read_bytes()) != expected[name]:
            bad.add(name)
    if args.reproduce:
        with tempfile.TemporaryDirectory() as tmp:
            generated = create(Path(tmp))
        bad.update(set(generated) ^ set(expected))
        bad.update(n for n, data in generated.items() if sha(data) != expected.get(n))
    print(f"inputs={len(expected)} failures={len(bad)}")
    for name in sorted(bad):
        print(name)
    return int(bool(bad))


if __name__ == "__main__":
    raise SystemExit(main())
