// SPDX-License-Identifier: GPL-3.0-only
// Media probing: format + tags + embedded artwork. Runs inside the isolated
// scan worker process. Every read is bounded (FR-SEC-01).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace fidenne {

#ifdef FIDENNE_TEST_HOOKS
extern int64_t probe_test_fail_from;   // a read that ends behind this byte fails like a bad disk; -1: none
#endif

struct ProbeResult {
    bool ok = false;
    std::string error;           // enum word when !ok
    std::string codec;           // flac | wav | aiff | mp3 | alac | aac | dsf | dff
    int64_t sample_rate_hz = 0;
    int bit_depth = 0;
    int channels = 0;
    bool is_lossless = false;
    bool is_dsd = false;
    bool is_float = false;       // floating point PCM
    bool is_pcm_int = false;     // integer PCM (wav/aiff) or flac
    int64_t duration_ms = 0;
    int64_t audio_offset = 0;    // first byte of audio data (header region ends here)
    int64_t audio_bytes = 0;     // bytes of audio data when known (wav/aiff)
    int block_align = 0;         // wav/aiff bytes per frame
    int64_t fp_offset = 0, fp_bytes = 0;   // audio region of the fingerprint where audio_offset / audio_bytes do not name it
    std::string content_fp;      // fingerprint of the audio, "" = none (see audio_fingerprint in probe.cpp)
    std::string mp3_seek;        // "xing:<frames>:<toc-hex>" or "cbr:<bitrate>" for seek mapping
    // tags
    std::string title, artist, album, album_artist, credits, musicbrainz_id, isrc, year;
    int disc_no = 0, track_no = 0;
    // artwork (embedded, else folder image)
    std::vector<uint8_t> art;
    std::string art_mime;
};

// want_art = false leaves the pictures out (used when only the fingerprint is asked for).
ProbeResult probe_file(const std::string& path, bool want_art = true);

// A sample proves something when it holds at least 128 different 4-byte windows. Measured in 32 KiB: encoded silence 57 at
// most (244 with the first frame of an MP3, which describes the file), tones 141 and more, music 8,000 and more.
bool telling_sample(const std::vector<uint8_t>& b);

// Extensions we index (lower case, without dot).
bool is_indexed_extension(const std::string& name);

} // namespace fidenne
