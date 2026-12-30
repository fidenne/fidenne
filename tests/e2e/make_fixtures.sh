#!/usr/bin/env bash
# Generates a small test library with ffmpeg (test-time tool only; not shipped).
set -euo pipefail
OUT=${1:?usage: make_fixtures.sh <dir>}
mkdir -p "$OUT/Album A" "$OUT/Album B" "$OUT/Edge" "$OUT/한글"
F="ffmpeg -hide_banner -loglevel error -y"
SINE="-f lavfi -i sine=frequency=440:sample_rate=44100:duration=12"
# cover image (PNG source, embedded as JPEG/PNG by ffmpeg)
$F -f lavfi -i "testsrc=size=600x600:rate=1" -frames:v 1 "$OUT/Album A/cover.png"
$F -f lavfi -i "testsrc2=size=500x500:rate=1" -frames:v 1 /tmp/fid_art.jpg
META=(-metadata title="Sine One" -metadata artist="Test Artist" -metadata album="Album A" -metadata album_artist="Test Artist" -metadata track=1 -metadata date=2024 -metadata genre=Test)
$F $SINE -ac 2 -c:a flac -sample_fmt s16 "${META[@]}" "$OUT/Album A/01 Sine One.flac"
$F $SINE -i /tmp/fid_art.jpg -map 0:a -map 1:v -c:a flac -ac 2 -c:v mjpeg -disposition:v attached_pic \
   -metadata title="Sine Two" -metadata artist="Test Artist" -metadata album="Album A" -metadata track=2 "$OUT/Album A/02 Sine Two.flac"
$F -f lavfi -i "sine=frequency=330:sample_rate=96000:duration=10" -ac 2 -c:a flac -sample_fmt s32 -metadata title="Hi Res" -metadata artist="Test Artist" -metadata album="Album A" -metadata track=3 "$OUT/Album A/03 Hi Res.flac"
$F $SINE -ac 2 -c:a pcm_s16le -metadata title="Wave" -metadata artist="Wav Artist" -metadata album="Album B" "$OUT/Album B/wave.wav"
$F $SINE -ac 2 -c:a pcm_s24be -write_id3v2 1 -metadata title="Aiff" -metadata artist="Aiff Artist" -metadata album="Album B" "$OUT/Album B/aiff.aiff"
$F $SINE -i /tmp/fid_art.jpg -map 0:a -map 1:v -c:a libmp3lame -b:a 192k -c:v mjpeg -id3v2_version 3 -metadata title="Mp3 CBR" -metadata artist="Mp3 Artist" -metadata album="Album B" "$OUT/Album B/cbr.mp3"
$F $SINE -c:a libmp3lame -q:a 4 -metadata title="Mp3 VBR" -metadata artist="Mp3 Artist" -metadata album="Album B" "$OUT/Album B/vbr.mp3"
$F $SINE -ac 2 -c:a alac -metadata title="Alac" -metadata artist="Apple Artist" -metadata album="Album B" "$OUT/Album B/alac.m4a"
$F $SINE -ac 2 -c:a aac -b:a 128k -metadata title="Aac" -metadata artist="Apple Artist" -metadata album="Album B" "$OUT/Album B/aac.m4a"
$F -f lavfi -i "sine=frequency=440:sample_rate=22050:duration=5" -c:a flac -metadata title="Low Rate" "$OUT/Edge/lowrate.flac"
$F -f lavfi -i "sine=frequency=440:sample_rate=48000:duration=5" -af "pan=5.1|c0=c0|c1=c0|c2=c0|c3=c0|c4=c0|c5=c0" -c:a flac -metadata title="Six Ch" "$OUT/Edge/sixch.flac"
$F $SINE -ac 2 -c:a pcm_f32le -metadata title="Float" "$OUT/Edge/float.wav"
# corrupt FLAC: valid magic, truncated metadata
printf 'fLaC\x00\x00\x00\x22\x12\x00' > "$OUT/Edge/broken.flac"
# Korean file name in NFD (as macOS writes it)
NFD=$(python3 -c 'import unicodedata;print(unicodedata.normalize("NFD","노래.flac"),end="")')
$F $SINE -ac 2 -c:a flac -metadata title="한국어 노래" -metadata artist="가수" -metadata album="앨범" "$OUT/한글/$NFD"
# minimal DSF header (DSD64 stereo, no audio) to exercise the DSD refusal
python3 - "$OUT/Edge/dsd.dsf" <<'PY'
import struct,sys
fmt=struct.pack('<4sQIIIIIIQII',b'fmt ',52,1,0,2,2,2822400,1,2822400*2,4096,0)
data_len=12+4096*2
hdr=struct.pack('<4sQQQ',b'DSD ',28,28+52+data_len,0)
data=struct.pack('<4sQ',b'data',data_len)+b'\x69'*(4096*2)
open(sys.argv[1],'wb').write(hdr+fmt+data)
PY
# long hi-res WAV used by the revoke test (stream must still be running)
$F -f lavfi -i "sine=frequency=500:sample_rate=96000:duration=60" -ac 2 -c:a pcm_s24le -metadata title="Long Wave" "$OUT/Edge/long.wav"
# hidden file must be skipped
cp "$OUT/Album A/01 Sine One.flac" "$OUT/Album A/.hidden.flac"
