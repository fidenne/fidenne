#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Synthetic music for the perf harness, written in pure Python (no ffmpeg, runs on Linux and macOS).

  gen_library.py tree <dir> [--tracks N] [--tracks-per-album N] [--albums-per-artist N]
                       [--seconds S] [--seed N] [--sparse-kib K]
      A tagged FLAC library of N tracks (default 10000): <dir>/Artist NNNN/Album NN/NN Title.flac.
      Every file has a real STREAMINFO (declared length S seconds, default 200), a VORBIS_COMMENT
      block and one tiny valid audio frame, so the scanner sees a normal track without the disk cost
      of real audio. Some names and tags are Korean or Japanese on purpose (NFC). --sparse-kib pads
      each file to that size with a sparse hole, so on-disk use stays small.
      The tree is deterministic for a given seed and N; an existing complete tree is reused.

  gen_library.py audio <file.flac> [--seconds S] [--rate HZ] [--bits 16|24] [--title T]
      One real stereo FLAC (verbatim subframes, so it is about the size of PCM) with a two-tone
      signal plus noise, used by stream_load.sh for original and opus-256 streams.
"""
import array, math, os, random, struct, sys

# ---------------- FLAC writer ----------------
CRC8 = []
for i in range(256):
    c = i
    for _ in range(8):
        c = ((c << 1) ^ 0x07) & 0xFF if c & 0x80 else (c << 1) & 0xFF
    CRC8.append(c)
CRC16 = []
for i in range(256):
    c = i << 8
    for _ in range(8):
        c = ((c << 1) ^ 0x8005) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    CRC16.append(c)


def crc8(b):
    c = 0
    for x in b:
        c = CRC8[c ^ x]
    return c


def crc16(b):
    c = 0
    t = CRC16
    for x in b:
        c = ((c << 8) & 0xFFFF) ^ t[(c >> 8) ^ x]
    return c


RATE_CODE = {88200: 0b0001, 176400: 0b0010, 192000: 0b0011, 8000: 0b0100, 16000: 0b0101, 22050: 0b0110,
             24000: 0b0111, 32000: 0b1000, 44100: 0b1001, 48000: 0b1010, 96000: 0b1011}
BITS_CODE = {8: 0b001, 12: 0b010, 16: 0b100, 20: 0b101, 24: 0b110}


def utf8_num(n):
    """FLAC frame number: UTF-8 style variable-length code (up to 31 bits)."""
    if n < 0x80:
        return bytes([n])
    for nbytes, lim in ((2, 0x800), (3, 0x10000), (4, 0x200000), (5, 0x4000000), (6, 0x80000000)):
        if n < lim:
            break
    out = []
    for _ in range(nbytes - 1):
        out.append(0x80 | (n & 0x3F))
        n >>= 6
    out.append(((0xFF << (8 - nbytes)) & 0xFF) | n)
    return bytes(reversed(out))


def frame(index, chans, rate, bits):
    """chans: list of per-channel sample arrays (same length). Verbatim subframes."""
    n = len(chans[0])
    hdr = bytearray(b'\xff\xf8')
    if n == 4096:
        bs_code, bs_tail = 0b1100, b''
    elif n <= 256:
        bs_code, bs_tail = 0b0110, bytes([n - 1])
    else:
        bs_code, bs_tail = 0b0111, struct.pack('>H', n - 1)
    hdr.append((bs_code << 4) | RATE_CODE.get(rate, 0))
    hdr.append(((len(chans) - 1) << 4) | (BITS_CODE[bits] << 1))
    hdr += utf8_num(index) + bs_tail
    hdr.append(crc8(hdr))
    body = bytearray(hdr)
    for ch in chans:
        body.append(0x02)                      # VERBATIM, no wasted bits
        if bits == 16:
            a = array.array('h', ch)
            if sys.byteorder == 'little':
                a.byteswap()
            body += a.tobytes()
        else:
            for s in ch:
                body += (s & 0xFFFFFF).to_bytes(3, 'big')
    body += struct.pack('>H', crc16(body))
    return bytes(body)


def streaminfo(rate, nch, bits, total, min_frame=0, max_frame=0, block=4096, last=False):
    si = struct.pack('>HH', 16 if block < 16 else block, block)
    si += min_frame.to_bytes(3, 'big') + max_frame.to_bytes(3, 'big')
    v = (rate << 44) | ((nch - 1) << 41) | ((bits - 1) << 36) | total
    si += v.to_bytes(8, 'big') + b'\x00' * 16
    return bytes([(0x80 if last else 0) | 0]) + len(si).to_bytes(3, 'big') + si


def vorbis_comment(tags, last):
    vendor = b'fidenne gen_library'
    body = struct.pack('<I', len(vendor)) + vendor + struct.pack('<I', len(tags))
    for k, v in tags:
        e = f"{k}={v}".encode('utf-8')
        body += struct.pack('<I', len(e)) + e
    return bytes([(0x80 if last else 0) | 4]) + len(body).to_bytes(3, 'big') + body


def write_meta_flac(path, tags, seconds, rate=44100, sparse_kib=0):
    total = int(seconds * rate)
    fr = frame(0, [[0] * 192, [0] * 192], rate, 16)
    data = b'fLaC' + streaminfo(rate, 2, 16, total, len(fr), len(fr)) + vorbis_comment(tags, True) + fr
    with open(path, 'wb') as f:
        f.write(data)
        if sparse_kib and sparse_kib * 1024 > len(data):
            f.truncate(sparse_kib * 1024)


def write_audio_flac(path, seconds, rate, bits, title):
    nch, block = 2, 4096
    total = int(seconds * rate)
    amp = (1 << (bits - 1)) * 0.3
    rnd = random.Random(1)
    frames, mn, mx = [], 1 << 30, 0
    w1, w2 = 2 * math.pi * 440 / rate, 2 * math.pi * 1250 / rate
    for fi, start in enumerate(range(0, total, block)):
        n = min(block, total - start)
        left, right = [], []
        for i in range(start, start + n):
            s = math.sin(w1 * i) * amp + math.sin(w2 * i) * amp * 0.4
            left.append(int(s + rnd.uniform(-amp * 0.02, amp * 0.02)))
            right.append(int(s * 0.8 + rnd.uniform(-amp * 0.02, amp * 0.02)))
        fr = frame(fi, [left, right], rate, bits)
        mn, mx = min(mn, len(fr)), max(mx, len(fr))
        frames.append(fr)
    tags = [('TITLE', title), ('ARTIST', 'Perf Artist'), ('ALBUM', 'Perf Album'), ('TRACKNUMBER', '1')]
    with open(path + '.tmp', 'wb') as f:
        f.write(b'fLaC' + streaminfo(rate, nch, bits, total, mn, mx, block) + vorbis_comment(tags, True))
        for fr in frames:
            f.write(fr)
    os.replace(path + '.tmp', path)


# ---------------- library tree ----------------
WORDS = ['Blue', 'Night', 'River', 'Glass', 'Summer', 'Echo', 'Paper', 'Signal', 'Morning', 'Static',
         'Velvet', 'Harbor', 'Silver', 'Window', 'Ember', 'Orbit', 'Quiet', 'Lantern', 'North', 'Tide']
KO = ['바람', '노을', '새벽', '여름', '별빛', '골목', '파도', '기억']
JA = ['夜明け', '風景', '花火', '雨音', '光', '遠い街']
GENRES = ['Rock', 'Jazz', 'Classical', 'Electronic', 'Pop', 'Folk', 'Ambient', 'Hip-Hop']


def tree(out, tracks, per_album, per_artist, seconds, seed, sparse_kib):
    stamp = os.path.join(out, '.gen_library.json')
    want = f'{{"tracks": {tracks}, "per_album": {per_album}, "per_artist": {per_artist}, "seconds": {seconds}, "seed": {seed}, "sparse_kib": {sparse_kib}}}'
    if os.path.exists(stamp) and open(stamp).read() == want:
        print(f"reuse {out} ({tracks} tracks)")
        return 0
    rnd = random.Random(seed)
    n = 0
    artist = 0
    while n < tracks:
        artist += 1
        lang = artist % 10
        if lang == 3:
            aname = f"{rnd.choice(KO)}{rnd.choice(KO)} {artist:04d}"
        elif lang == 7:
            aname = f"{rnd.choice(JA)} {artist:04d}"
        else:
            aname = f"{rnd.choice(WORDS)} {rnd.choice(WORDS)} {artist:04d}"
        for al in range(1, per_artist + 1):
            if n >= tracks:
                break
            album = f"{rnd.choice(WORDS)} {al:02d}"
            year = str(1970 + rnd.randrange(55))
            genre = rnd.choice(GENRES)
            d = os.path.join(out, f"Artist {artist:04d}", f"Album {al:02d}")
            os.makedirs(d, exist_ok=True)
            for t in range(1, per_album + 1):
                if n >= tracks:
                    break
                n += 1
                title = f"{rnd.choice(WORDS)} {rnd.choice(WORDS)}" if lang not in (3, 7) else (
                    f"{rnd.choice(KO)}의 {rnd.choice(KO)}" if lang == 3 else f"{rnd.choice(JA)}の{rnd.choice(JA)}")
                tags = [('TITLE', title), ('ARTIST', aname), ('ALBUMARTIST', aname), ('ALBUM', album),
                        ('TRACKNUMBER', str(t)), ('DATE', year), ('GENRE', genre)]
                write_meta_flac(os.path.join(d, f"{t:02d} Track {n:06d}.flac"), tags,
                                seconds + rnd.randrange(-60, 61), sparse_kib=sparse_kib)
        if artist % 100 == 0:
            print(f"  {n} tracks", flush=True)
    with open(stamp, 'w') as f:
        f.write(want)
    print(f"wrote {n} tracks under {out}")
    return 0


def opt(args, name, default):
    if name in args:
        return type(default)(args[args.index(name) + 1])
    return default


def main(argv):
    if len(argv) < 3 or argv[1] not in ('tree', 'audio'):
        print(__doc__)
        return 64
    a = argv[3:]
    if argv[1] == 'tree':
        return tree(argv[2], opt(a, '--tracks', 10000), opt(a, '--tracks-per-album', 10),
                    opt(a, '--albums-per-artist', 10), opt(a, '--seconds', 200), opt(a, '--seed', 1),
                    opt(a, '--sparse-kib', 0))
    write_audio_flac(argv[2], opt(a, '--seconds', 60.0), opt(a, '--rate', 44100), opt(a, '--bits', 16),
                     opt(a, '--title', 'Perf Tone'))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
