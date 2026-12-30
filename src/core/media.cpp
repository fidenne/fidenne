// SPDX-License-Identifier: GPL-3.0-only
#include "media.hpp"
#include "common/util.hpp"

#include <FLAC/stream_decoder.h>
#include <opusenc.h>
#include "dr_wav.h"

#include <cstdlib>
#include <cstring>
#include <vector>
#include "platform/files.hpp"
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fidenne {

bool valid_tier(const std::string& t) { return t == "original" || t == "opus-256" || t == "opus-128"; }
// Required on every request that depends on what the receiver can play.
bool valid_platform(const std::string& p) { return p == "windows" || p == "macos" || p == "ios" || p == "ipados" || p == "linux" || p == "android"; }

std::string engine_refusal(const TrackRow& t) {
    if (t.is_dsd) return "dsd";
    if (t.sample_rate_hz < 44100) return "sample_rate_too_low";
    if (t.channels > 2) return "channels";
    if (t.is_float) return "needs_conversion";
    return "";
}

namespace {
bool apple_platform(const std::string& p) { return p == "macos" || p == "ios" || p == "ipados"; }
bool apple_only(const TrackRow& t) { return t.codec == "alac" || t.codec == "aac"; }
bool transcodable(const TrackRow& t) { return t.codec == "flac" || t.codec == "wav" || t.codec == "aiff"; }
std::string container_of(const std::string& c) {
    if (c == "alac" || c == "aac") return "mp4";
    return c;
}
}

TierDecision decide_tier(const TrackRow& t, const std::string& tier, const std::string& platform, int64_t start_ms) {
    TierDecision d;
    if (t.status == "offline") { d.code = "offline"; return d; }
    if (t.status == "missing") { d.code = "not_found"; return d; }   // as before the row was kept; track_meta says "missing"
    if (t.status == "corrupt") { d.code = "corrupt"; return d; }
    std::string er = engine_refusal(t);
    if (!er.empty()) { d.code = er; return d; }
    if (apple_only(t) && !apple_platform(platform)) { d.code = "unsupported"; return d; }
    if (start_ms < 0 || (t.duration_ms > 0 && start_ms >= t.duration_ms)) { d.code = "bad_request"; return d; }
    bool want_opus = tier != "original";
    if (want_opus && transcodable(t)) {
        d.transcode = true;
        d.effective_tier = tier;
        d.codec_info = {{"codec", "opus"}, {"container", "ogg"}, {"sample_rate_hz", 48000}, {"channels", t.channels},
                        {"bitrate_bps", tier == "opus-256" ? 256000 : 128000}, {"cbr", true},
                        {"source_sample_rate_hz", t.sample_rate_hz}};
    } else {
        // original, or a lossy/ALAC source asked for Opus: send untouched (FR-SRV-05).
        if (apple_only(t) && start_ms > 0) { d.code = "unsupported"; return d; }   // MP4 seek not offered in v1
        d.effective_tier = "original";
        d.codec_info = {{"codec", t.codec}, {"container", container_of(t.codec)}, {"sample_rate_hz", t.sample_rate_hz},
                        {"bit_depth", t.bit_depth}, {"channels", t.channels}, {"is_lossless", t.is_lossless}};
    }
    d.accepted = true;
    return d;
}

json tiers_json(const TrackRow& t, const std::string& platform) {
    json j = json::object();
    for (const char* tier : {"original", "opus-256", "opus-128"}) {
        TierDecision d = decide_tier(t, tier, platform, 0);
        j[tier] = d.accepted ? (d.effective_tier == tier ? std::string("ok") : "as_" + d.effective_tier) : d.code;
    }
    return j;
}

// ---------------- original seek planning ----------------
namespace {

#ifdef _WIN32
static std::string flac_path(const std::string& path) {
    return platform::narrow(platform::win_path(path)).value_or("");
}
#else
static const std::string& flac_path(const std::string& path) { return path; }
#endif

struct FlacSeekCtx { uint64_t last_sample = 0; uint32_t last_block = 0; bool got = false; };

FLAC__StreamDecoderWriteStatus seek_write_cb(const FLAC__StreamDecoder*, const FLAC__Frame* f, const FLAC__int32* const[], void* u) {
    auto* c = static_cast<FlacSeekCtx*>(u);
    c->last_sample = f->header.number.sample_number;
    c->last_block = f->header.blocksize;
    c->got = true;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}
void quiet_err_cb(const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void*) {}

bool flac_aligned(const std::string& path, const TrackRow& t, int64_t start_ms, OriginalPlan& p) {
    FLAC__StreamDecoder* d = FLAC__stream_decoder_new();
    if (!d) return false;
    FlacSeekCtx c;
    bool ok = false;
    if (FLAC__stream_decoder_init_file(d, flac_path(path).c_str(), seek_write_cb, nullptr, quiet_err_cb, &c) == FLAC__STREAM_DECODER_INIT_STATUS_OK &&
        FLAC__stream_decoder_process_until_end_of_metadata(d)) {
        uint64_t target = uint64_t(start_ms) * uint64_t(t.sample_rate_hz) / 1000;
        if (FLAC__stream_decoder_seek_absolute(d, target)) {
            // The frame holding the target was decoded during the seek; its
            // successor starts at a frame boundary we can send from.
            FLAC__uint64 pos = 0;
            if (c.got && FLAC__stream_decoder_get_decode_position(d, &pos)) {
                // last_sample may be the trimmed target; compute next boundary.
                uint64_t frame_start = c.last_sample;
                uint64_t next = frame_start + c.last_block;
                p.start_byte = int64_t(pos);
                p.actual_start_ms = int64_t(next * 1000 / uint64_t(t.sample_rate_hz));
                p.actual_start_frame = int64_t(next);
                ok = p.start_byte > 0;
            }
        }
    }
    FLAC__stream_decoder_finish(d);
    FLAC__stream_decoder_delete(d);
    return ok;
}

bool mp3_sync_at(const uint8_t* h) {
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return false;
    int ver = (h[1] >> 3) & 3, layer = (h[1] >> 1) & 3, br = h[2] >> 4, sr = (h[2] >> 2) & 3;
    return ver != 1 && layer == 1 && br != 0 && br != 15 && sr != 3;
}
int mp3_frame_len(const uint8_t* h) {
    static const int br_v1[] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320};
    static const int br_v2[] = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160};
    static const int sr_v1[] = {44100,48000,32000};
    int ver = (h[1] >> 3) & 3;
    int v = ver == 3 ? 1 : (ver == 2 ? 2 : 25);
    int bitrate = (v == 1 ? br_v1[h[2] >> 4] : br_v2[h[2] >> 4]) * 1000;
    int srate = sr_v1[(h[2] >> 2) & 3] / (v == 1 ? 1 : (v == 2 ? 2 : 4));
    int spf = v == 1 ? 1152 : 576;
    return (spf / 8) * bitrate / srate + ((h[2] >> 1) & 1);
}

bool mp3_aligned(const std::string& path, const TrackRow& t, int64_t start_ms, OriginalPlan& p) {
    if (t.duration_ms <= 0 || t.audio_bytes <= 0) return false;
    int64_t guess = t.audio_offset;
    const std::string& h = t.seek_hint;
    if (h.rfind("xing:", 0) == 0) {
        size_t c2 = h.find(':', 5);
        auto toc = from_hex(h.substr(c2 + 1));
        if (!toc || toc->size() != 100) return false;
        double pct = double(start_ms) * 100.0 / double(t.duration_ms);
        int i = std::min(99, std::max(0, int(pct)));
        double fa = (*toc)[size_t(i)], fb = i < 99 ? (*toc)[size_t(i + 1)] : 256.0;
        double fx = fa + (fb - fa) * (pct - i);
        guess = t.audio_offset + int64_t(fx / 256.0 * double(t.audio_bytes));
        p.exact = false;
    } else if (h.rfind("cbr:", 0) == 0) {
        int64_t br = std::atoll(h.c_str() + 4);
        if (br <= 0) return false;
        guess = t.audio_offset + start_ms * br / 8000;
    } else return false;
    int fd = fileops::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    std::vector<uint8_t> buf(65536 + 8);
    ssize_t n = fileops::pread(fd, buf.data(), buf.size(), guess);
    fileops::close(fd);
    for (ssize_t i = 0; n > 8 && i + 4 < n - 4; ++i) {
        if (!mp3_sync_at(&buf[size_t(i)])) continue;
        int fl = mp3_frame_len(&buf[size_t(i)]);
        if (fl <= 4 || i + fl + 4 > n || !mp3_sync_at(&buf[size_t(i + fl)])) continue;
        p.start_byte = guess + i;
        double frac = double(p.start_byte - t.audio_offset) / double(t.audio_bytes);
        p.actual_start_ms = int64_t(frac * double(t.duration_ms));
        return true;
    }
    return false;
}

} // namespace

bool file_matches_index(const std::string& path, const TrackRow& t) {
    fileops::FileStat st{};
    if (fileops::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    int64_t mtime_ns = int64_t(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
    return st.st_size == t.file_size && mtime_ns == t.mtime_ns;
}

bool plan_original(const std::string& path, const TrackRow& t, int64_t start_ms, OriginalPlan& p, std::string& code) {
    fileops::FileStat st{};
    if (fileops::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) { code = "offline"; return false; }
    p = {};
    p.total_bytes = st.st_size;
    p.end_byte = p.total_bytes;
    if (start_ms <= 0) { p.header_bytes = 0; p.start_byte = 0; p.actual_start_ms = 0; p.actual_start_frame = 0; return true; }
    if (t.audio_offset <= 0 || t.audio_offset >= p.total_bytes) { code = "unsupported"; return false; }
    p.header_bytes = t.audio_offset;
    bool ok = false;
    if ((t.codec == "wav" || t.codec == "aiff") && t.block_align > 0 && t.sample_rate_hz > 0) {
        int64_t frame = start_ms * t.sample_rate_hz / 1000;
        p.start_byte = t.audio_offset + frame * t.block_align;
        p.actual_start_ms = frame * 1000 / t.sample_rate_hz;
        p.actual_start_frame = frame;
        ok = p.start_byte < t.audio_offset + t.audio_bytes;
    } else if (t.codec == "flac") ok = flac_aligned(path, t, start_ms, p);
    else if (t.codec == "mp3") ok = mp3_aligned(path, t, start_ms, p);
    if (!ok || p.start_byte < p.header_bytes || p.start_byte >= p.total_bytes) { code = "unsupported"; return false; }
    // A seeked stream stops at the end of the audio data, so trailing chunks
    // (ID3, LIST) are not mistaken for audio by a decoder.
    if (t.audio_bytes > 0 && t.audio_offset + t.audio_bytes <= p.total_bytes && t.audio_offset + t.audio_bytes > p.start_byte)
        p.end_byte = t.audio_offset + t.audio_bytes;
    return true;
}

std::string stream_original(const std::string& path, const OriginalPlan& p, const std::atomic<bool>& cancel, const Sink& sink, int64_t& bytes) {
    bytes = 0;
    int fd = fileops::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "io_error";
#ifndef _WIN32
    posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif
    std::vector<uint8_t> buf(65536);
    auto send_range = [&](int64_t from, int64_t to) -> std::string {
        int64_t off = from;
        while (off < to) {
            if (cancel) return "cancelled";
            size_t want = size_t(std::min<int64_t>(int64_t(buf.size()), to - off));
            ssize_t r = fileops::pread(fd, buf.data(), want, off);
            if (r <= 0) return "io_error";
            if (!sink(buf.data(), size_t(r))) return cancel ? "cancelled" : "peer_closed";
            off += r; bytes += r;
        }
        return "";
    };
    std::string why;
#ifdef FIDENNE_TEST_HOOKS
    // Simulates a read stuck on a hung mount: ignores cancel while the flag exists.
    if (const char* f = std::getenv("FIDENNE_TEST_STREAM_HANG_FLAG"))
        while (fileops::access(f, F_OK) == 0) ::usleep(200000);
#endif
    if (p.header_bytes > 0) why = send_range(0, p.header_bytes);
    if (why.empty()) why = send_range(p.start_byte, p.end_byte);
    fileops::close(fd);
    return why.empty() ? "complete" : why;
}

// ---------------- Opus pipeline ----------------
namespace {

struct OpusCtx {
    const Sink* sink;
    const std::atomic<bool>* cancel;
    std::vector<uint8_t> pending;
    int64_t* bytes;
    bool failed = false;
    OggOpusEnc* enc = nullptr;
    int channels = 2;
    unsigned sample_rate = 0;
    bool mismatch = false;   // decoded stream differs from the indexed format
    int bps = 16;
    std::vector<float> fbuf;
    bool flush(bool force) {
        if (failed) return false;
        while (!pending.empty() && (force || pending.size() >= 32768)) {
            size_t n = std::min<size_t>(pending.size(), 65536);
            if (!(*sink)(pending.data(), n)) { failed = true; return false; }
            *bytes += int64_t(n);
            pending.erase(pending.begin(), pending.begin() + long(n));
        }
        return true;
    }
};

int ope_write(void* u, const unsigned char* p, opus_int32 len) {
    auto* c = static_cast<OpusCtx*>(u);
    c->pending.insert(c->pending.end(), p, p + len);
    return c->flush(false) ? 0 : 1;
}
int ope_close(void*) { return 0; }

FLAC__StreamDecoderWriteStatus enc_write_cb(const FLAC__StreamDecoder*, const FLAC__Frame* f, const FLAC__int32* const buf[], void* u) {
    auto* c = static_cast<OpusCtx*>(u);
    if (*c->cancel || c->failed) return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    unsigned n = f->header.blocksize, ch = f->header.channels;
    int bps = int(f->header.bits_per_sample);
    if (ch != unsigned(c->channels) || f->header.sample_rate != c->sample_rate) { c->mismatch = true; return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT; }
    if (bps < 4 || bps > 32) return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    float scale = 1.0f / float(1u << (bps - 1));
    c->fbuf.resize(size_t(n) * ch);
    for (unsigned i = 0; i < n; ++i)
        for (unsigned k = 0; k < ch; ++k) c->fbuf[size_t(i) * ch + k] = float(buf[k][i]) * scale;
    if (ope_encoder_write_float(c->enc, c->fbuf.data(), int(n)) != OPE_OK) return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

} // namespace

std::string stream_opus(const std::string& path, const TrackRow& t, int bitrate, int64_t start_ms,
                        const std::atomic<bool>& cancel, const Sink& sink, int64_t& bytes) {
    bytes = 0;
    OpusCtx c;
    c.sink = &sink; c.cancel = &cancel; c.bytes = &bytes; c.channels = t.channels; c.sample_rate = unsigned(t.sample_rate_hz);
    OpusEncCallbacks cb = {ope_write, ope_close};
    OggOpusComments* com = ope_comments_create();
    ope_comments_add(com, "ENCODER", "fidenne-core");
    int err = 0;
    c.enc = ope_encoder_create_callbacks(&cb, &c, com, opus_int32(t.sample_rate_hz), t.channels, 0, &err);
    if (!c.enc) { ope_comments_destroy(com); return "decode_error"; }
    ope_encoder_ctl(c.enc, OPUS_SET_BITRATE(bitrate));
    ope_encoder_ctl(c.enc, OPUS_SET_VBR(0));
    ope_encoder_ctl(c.enc, OPUS_SET_COMPLEXITY(8));
    std::string why = "complete";
    uint64_t start_frame = uint64_t(start_ms) * uint64_t(t.sample_rate_hz) / 1000;
    if (t.codec == "flac") {
        FLAC__StreamDecoder* d = FLAC__stream_decoder_new();
        bool ok = d && FLAC__stream_decoder_init_file(d, flac_path(path).c_str(), enc_write_cb, nullptr, quiet_err_cb, &c) == FLAC__STREAM_DECODER_INIT_STATUS_OK;
        if (ok) {
            if (start_frame > 0) ok = FLAC__stream_decoder_process_until_end_of_metadata(d) && FLAC__stream_decoder_seek_absolute(d, start_frame);
            if (ok) ok = FLAC__stream_decoder_process_until_end_of_stream(d);
        }
        if (d) { FLAC__stream_decoder_finish(d); FLAC__stream_decoder_delete(d); }
        if (!ok) why = cancel ? "cancelled" : (c.failed ? "peer_closed" : (c.mismatch ? "changed" : "decode_error"));
    } else {
        drwav w;
#ifdef _WIN32
        if (!drwav_init_file_w(&w, platform::win_path(path).c_str(), nullptr)) why = "decode_error";
#else
        if (!drwav_init_file(&w, path.c_str(), nullptr)) why = "decode_error";
#endif
        else if (int(w.channels) != t.channels || int64_t(w.sampleRate) != t.sample_rate_hz) {
            // The encoder was set up for the indexed format; a different file
            // would make it read past the decode buffer.
            why = "changed";
            drwav_uninit(&w);
        } else {
            if (start_frame > 0 && !drwav_seek_to_pcm_frame(&w, start_frame)) why = "decode_error";
            std::vector<float> fb(size_t(4096) * w.channels);
            while (why == "complete") {
                if (cancel) { why = "cancelled"; break; }
                drwav_uint64 got = drwav_read_pcm_frames_f32(&w, 4096, fb.data());
                if (got == 0) break;
                if (ope_encoder_write_float(c.enc, fb.data(), int(got)) != OPE_OK || c.failed) { why = c.failed ? "peer_closed" : "decode_error"; break; }
            }
            drwav_uninit(&w);
        }
    }
    if (why == "complete") {
        if (ope_encoder_drain(c.enc) != OPE_OK || !c.flush(true)) why = c.failed ? "peer_closed" : "decode_error";
    }
    ope_encoder_destroy(c.enc);
    ope_comments_destroy(com);
    return why;
}

} // namespace fidenne
