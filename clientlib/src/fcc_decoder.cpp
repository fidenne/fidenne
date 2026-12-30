// SPDX-License-Identifier: Apache-2.0
// Stream decoder: compressed bytes in (any thread), float32 PCM out (any
// other thread). Decoding runs on a private thread that pulls from a bounded
// byte buffer, so the pull-style dr_libs / opusfile decoders work on a
// network stream without ever writing audio to disk.
//
// dr_flac, dr_wav and dr_mp3 (public domain or MIT-0) are compiled into this
// translation unit with static linkage so they never clash with another copy
// in the host program.
#include "fidenne_core_client.h"

#define DRFLAC_API static
#define DRFLAC_PRIVATE static
#define DRWAV_API static
#define DRWAV_PRIVATE static
#define DRMP3_API static
#define DRMP3_PRIVATE static
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_OGG
#define DR_WAV_IMPLEMENTATION
#define DR_WAV_NO_STDIO
#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#include "dr_flac.h"
#include "dr_wav.h"
#include "dr_mp3.h"

#ifdef FCC_WITH_OPUS
#include <opusfile.h>
#endif

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

enum class Codec { Flac, Wav, Mp3, Opus, None };

Codec codec_of(const char* c) {
    if (!c) return Codec::None;
    std::string s = c;
    if (s == "flac") return Codec::Flac;
    if (s == "wav" || s == "aiff") return Codec::Wav;   // dr_wav reads RIFF, RF64, W64 and AIFF
    if (s == "mp3") return Codec::Mp3;
#ifdef FCC_WITH_OPUS
    if (s == "opus") return Codec::Opus;
#endif
    return Codec::None;
}

constexpr uint32_t kChunkFrames = 1024;
constexpr uint32_t kRingFrames = 16384;

} // namespace

struct fcc_decoder {
    Codec codec = Codec::None;
    size_t max_in = 4u << 20;

    std::mutex mu;
    std::condition_variable cv_in, cv_room;
    std::string in;          // compressed bytes not yet read; in_off marks the read position
    size_t in_off = 0;
    bool input_ended = false;
    bool stop = false;
    uint64_t pos = 0;        // bytes the decoder has consumed

    std::vector<float> ring; // PCM ring, kRingFrames * channels
    size_t ring_r = 0, ring_fill = 0;   // in frames
    fcc_pcm_format fmt{};
    bool fmt_known = false;
    bool finished = false;   // decoder thread is done producing
    uint32_t end_status = FCC_ERR_CLOSED;
    std::atomic<uint64_t> frames_out{0};

    std::thread th;

    // ---- byte source for the pull decoders (decoder thread) ----
    // Blocks until n bytes are there or the input ended: the pull decoders
    // take a short read as end of stream, so a read is short only at the end.
    size_t pull(void* dst, size_t n) {
        size_t done = 0;
        std::unique_lock<std::mutex> g(mu);
        while (done < n) {
            cv_in.wait(g, [&] { return stop || input_ended || in.size() > in_off; });
            if (stop) return 0;
            size_t avail = in.size() - in_off;
            if (!avail) break;   // input ended
            size_t k = std::min(n - done, avail);
            std::memcpy(static_cast<char*>(dst) + done, in.data() + in_off, k);
            in_off += k;
            pos += k;
            done += k;
            if (in_off > (1u << 16) && in_off * 2 > in.size()) { in.erase(0, in_off); in_off = 0; }
            g.unlock();
            cv_room.notify_all();   // input room for the writer
            g.lock();
        }
        return done;
    }
    bool skip(uint64_t n) {
        char tmp[4096];
        while (n) {
            size_t k = pull(tmp, size_t(std::min<uint64_t>(n, sizeof tmp)));
            if (!k) return false;
            n -= k;
        }
        return true;
    }
    // Forward-only seeking: the network stream cannot go back.
    bool seek(int64_t offset, bool from_start) {
        uint64_t cur;
        { std::lock_guard<std::mutex> g(mu); cur = pos; }
        int64_t target = from_start ? offset : int64_t(cur) + offset;
        if (target < int64_t(cur)) return false;
        return skip(uint64_t(target) - cur);
    }

    // ---- PCM out (decoder thread) ----
    bool emit(const float* p, uint32_t frames) {
        const uint32_t ch = fmt.channels;
        while (frames) {
            std::unique_lock<std::mutex> g(mu);
            cv_room.wait(g, [&] { return stop || ring_fill < kRingFrames; });
            if (stop) return false;
            uint32_t room = uint32_t(kRingFrames - ring_fill);
            uint32_t k = std::min(room, frames);
            for (uint32_t i = 0; i < k; ++i) {
                size_t slot = (ring_r + ring_fill + i) % kRingFrames;
                std::memcpy(&ring[slot * ch], p + size_t(i) * ch, ch * sizeof(float));
            }
            ring_fill += k;
            p += size_t(k) * ch;
            frames -= k;
        }
        return true;
    }
    void set_format(uint32_t rate, uint32_t ch, uint32_t bits, uint64_t total) {
        std::lock_guard<std::mutex> g(mu);
        fmt = {rate, ch, bits, total};
        ring.assign(size_t(kRingFrames) * ch, 0.f);
        fmt_known = true;
    }
    void finish(uint32_t status) {
        std::lock_guard<std::mutex> g(mu);
        // Ending without ever producing a format is a decode failure, not a
        // clean end (e.g. a header the stream could not be parsed from).
        if (status == FCC_ERR_CLOSED && fmt.channels == 0 && !stop) status = FCC_ERR_DECODE;
        finished = true;
        end_status = status;
    }

    void run() {
        uint32_t status = FCC_ERR_CLOSED;
        switch (codec) {
        case Codec::Flac: status = run_flac(); break;
        case Codec::Wav: status = run_wav(); break;
        case Codec::Mp3: status = run_mp3(); break;
        case Codec::Opus: status = run_opus(); break;
        default: status = FCC_ERR_UNSUPPORTED;
        }
        finish(status);
    }

    static bool usable(uint32_t rate, uint32_t ch) { return rate >= 8000 && rate <= 768000 && ch >= 1 && ch <= 8; }

    uint32_t run_flac() {
        drflac* f = drflac_open(
            [](void* u, void* b, size_t n) -> size_t { return static_cast<fcc_decoder*>(u)->pull(b, n); },
            [](void* u, int off, drflac_seek_origin o) -> drflac_bool32 {
                if (o == DRFLAC_SEEK_END) return DRFLAC_FALSE;
                return static_cast<fcc_decoder*>(u)->seek(off, o == DRFLAC_SEEK_SET) ? DRFLAC_TRUE : DRFLAC_FALSE;
            },
            [](void* u, drflac_int64* c) -> drflac_bool32 { auto* d = static_cast<fcc_decoder*>(u); std::lock_guard<std::mutex> g(d->mu); *c = drflac_int64(d->pos); return DRFLAC_TRUE; },
            this, nullptr);
        if (!f) return stop ? FCC_ERR_CLOSED : FCC_ERR_DECODE;
        if (!usable(f->sampleRate, f->channels)) { drflac_close(f); return FCC_ERR_UNSUPPORTED; }
        set_format(f->sampleRate, f->channels, f->bitsPerSample, f->totalPCMFrameCount);
        std::vector<float> buf(size_t(kChunkFrames) * f->channels);
        for (;;) {
            drflac_uint64 n = drflac_read_pcm_frames_f32(f, kChunkFrames, buf.data());
            if (!n || !emit(buf.data(), uint32_t(n))) break;
        }
        drflac_close(f);
        return FCC_ERR_CLOSED;
    }

    uint32_t run_wav() {
        drwav w;
        bool ok = drwav_init_ex(&w,
            [](void* u, void* b, size_t n) -> size_t { return static_cast<fcc_decoder*>(u)->pull(b, n); },
            [](void* u, int off, drwav_seek_origin o) -> drwav_bool32 {
                if (o == DRWAV_SEEK_END) return DRWAV_FALSE;  // not seekable from the end
                return static_cast<fcc_decoder*>(u)->seek(off, o == DRWAV_SEEK_SET) ? DRWAV_TRUE : DRWAV_FALSE;
            },
            [](void* u, drwav_int64* c) -> drwav_bool32 { auto* d = static_cast<fcc_decoder*>(u); std::lock_guard<std::mutex> g(d->mu); *c = drwav_int64(d->pos); return DRWAV_TRUE; },
            nullptr, this, nullptr, DRWAV_SEQUENTIAL, nullptr);   // stop at the audio chunk: a stream cannot seek back to it
        if (!ok) return stop ? FCC_ERR_CLOSED : FCC_ERR_DECODE;
        if (!usable(w.sampleRate, w.channels)) { drwav_uninit(&w); return FCC_ERR_UNSUPPORTED; }
        set_format(w.sampleRate, w.channels, w.bitsPerSample, w.totalPCMFrameCount);
        std::vector<float> buf(size_t(kChunkFrames) * w.channels);
        for (;;) {
            drwav_uint64 n = drwav_read_pcm_frames_f32(&w, kChunkFrames, buf.data());
            if (!n || !emit(buf.data(), uint32_t(n))) break;
        }
        drwav_uninit(&w);
        return FCC_ERR_CLOSED;
    }

    uint32_t run_mp3() {
        drmp3 m;
        bool ok = drmp3_init(&m,
            [](void* u, void* b, size_t n) -> size_t { return static_cast<fcc_decoder*>(u)->pull(b, n); },
            [](void* u, int off, drmp3_seek_origin o) -> drmp3_bool32 {
                if (o == DRMP3_SEEK_END) return DRMP3_FALSE;
                return static_cast<fcc_decoder*>(u)->seek(off, o == DRMP3_SEEK_SET) ? DRMP3_TRUE : DRMP3_FALSE;
            },
            [](void* u, drmp3_int64* c) -> drmp3_bool32 { auto* d = static_cast<fcc_decoder*>(u); std::lock_guard<std::mutex> g(d->mu); *c = drmp3_int64(d->pos); return DRMP3_TRUE; },
            nullptr, this, nullptr);
        if (!ok) return stop ? FCC_ERR_CLOSED : FCC_ERR_DECODE;
        if (!usable(m.sampleRate, m.channels)) { drmp3_uninit(&m); return FCC_ERR_UNSUPPORTED; }
        set_format(m.sampleRate, m.channels, 0, 0);
        std::vector<float> buf(size_t(kChunkFrames) * m.channels);
        for (;;) {
            drmp3_uint64 n = drmp3_read_pcm_frames_f32(&m, kChunkFrames, buf.data());
            if (!n || !emit(buf.data(), uint32_t(n))) break;
        }
        drmp3_uninit(&m);
        return FCC_ERR_CLOSED;
    }

    uint32_t run_opus() {
#ifdef FCC_WITH_OPUS
        OpusFileCallbacks cb{};
        cb.read = [](void* u, unsigned char* b, int n) -> int { return int(static_cast<fcc_decoder*>(u)->pull(b, size_t(n))); };
        int err = 0;
        OggOpusFile* of = op_open_callbacks(this, &cb, nullptr, 0, &err);
        if (!of) return stop ? FCC_ERR_CLOSED : FCC_ERR_DECODE;
        int ch = op_channel_count(of, -1);
        if (ch < 1 || ch > 2) { op_free(of); return FCC_ERR_UNSUPPORTED; }
        set_format(48000, uint32_t(ch), 0, 0);
        std::vector<float> buf(size_t(5760) * uint32_t(ch));
        uint32_t status = FCC_ERR_CLOSED;
        for (;;) {
            int n = op_read_float(of, buf.data(), int(buf.size()), nullptr);
            if (n == OP_HOLE) continue;
            if (n < 0) { status = FCC_ERR_DECODE; break; }
            if (n == 0 || !emit(buf.data(), uint32_t(n))) break;
        }
        op_free(of);
        return status;
#else
        return FCC_ERR_UNSUPPORTED;
#endif
    }
};

extern "C" {

int fcc_decoder_supports(const char* codec) { return codec_of(codec) != Codec::None; }

fcc_decoder* fcc_decoder_new(const char* codec, size_t max_input_bytes) {
    Codec c = codec_of(codec);
    if (c == Codec::None) return nullptr;
    auto* d = new fcc_decoder;
    d->codec = c;
    if (max_input_bytes) d->max_in = std::max<size_t>(max_input_bytes, 4096);
    d->th = std::thread([d] { d->run(); });
    return d;
}

uint32_t fcc_decoder_write(fcc_decoder* d, const uint8_t* bytes, size_t len, size_t* taken) {
    if (taken) *taken = 0;
    if (!d || !taken || (!bytes && len)) return FCC_ERR_ARG;
    {
        std::lock_guard<std::mutex> g(d->mu);
        if (d->input_ended || d->stop) return FCC_ERR_STATE;
        if (d->finished) { *taken = len; return FCC_OK; }   // decoder gave up early: drop the rest
        size_t pending = d->in.size() - d->in_off;
        size_t room = pending >= d->max_in ? 0 : d->max_in - pending;
        size_t k = std::min(room, len);
        d->in.append(reinterpret_cast<const char*>(bytes), k);
        *taken = k;
    }
    d->cv_in.notify_all();
    return FCC_OK;
}

void fcc_decoder_end_input(fcc_decoder* d) {
    if (!d) return;
    { std::lock_guard<std::mutex> g(d->mu); d->input_ended = true; }
    d->cv_in.notify_all();
}

uint32_t fcc_decoder_format(fcc_decoder* d, fcc_pcm_format* out) {
    if (!d || !out) return FCC_ERR_ARG;
    std::lock_guard<std::mutex> g(d->mu);
    if (d->fmt_known) { *out = d->fmt; return FCC_OK; }
    return d->finished ? d->end_status : uint32_t(FCC_AGAIN);
}

uint32_t fcc_decoder_read_f32(fcc_decoder* d, float* out, uint32_t max_frames, uint32_t* got) {
    if (got) *got = 0;
    if (!d || !out || !got) return FCC_ERR_ARG;
    uint32_t k = 0;
    {
        std::lock_guard<std::mutex> g(d->mu);
        if (!d->ring_fill) return d->finished ? d->end_status : uint32_t(FCC_AGAIN);
        const uint32_t ch = d->fmt.channels;
        k = uint32_t(std::min<size_t>(max_frames, d->ring_fill));
        for (uint32_t i = 0; i < k; ++i) {
            size_t slot = (d->ring_r + i) % kRingFrames;
            std::memcpy(out + size_t(i) * ch, &d->ring[slot * ch], ch * sizeof(float));
        }
        d->ring_r = (d->ring_r + k) % kRingFrames;
        d->ring_fill -= k;
    }
    d->cv_room.notify_all();
    d->frames_out += k;
    *got = k;
    return FCC_OK;
}

uint64_t fcc_decoder_frames_read(const fcc_decoder* d) { return d ? d->frames_out.load() : 0; }

void fcc_decoder_free(fcc_decoder* d) {
    if (!d) return;
    { std::lock_guard<std::mutex> g(d->mu); d->stop = true; }
    d->cv_in.notify_all();
    d->cv_room.notify_all();
    if (d->th.joinable()) d->th.join();
    delete d;
}

} // extern "C"
