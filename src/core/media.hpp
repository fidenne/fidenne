// SPDX-License-Identifier: GPL-3.0-only
// Media plane building blocks: tier policy (spec 4.2), original byte streaming
// with frame-aligned seek ([proposal] plan 2.1), and the in-memory Opus
// pipeline (FR-SRV-07: nothing is written to disk).
#pragma once
#include "library/library.hpp"

#include <atomic>
#include <functional>
#include <utility>
#include <string>

namespace fidenne {

struct TierDecision {
    bool accepted = false;
    std::string code;             // refusal code when !accepted
    std::string effective_tier;   // original | opus-256 | opus-128
    bool transcode = false;
    json codec_info;
};

bool valid_tier(const std::string& t);
bool valid_platform(const std::string& p);
// Engine refusal shared by every tier, or empty.
std::string engine_refusal(const TrackRow& t);
TierDecision decide_tier(const TrackRow& t, const std::string& tier, const std::string& platform, int64_t start_ms);
json tiers_json(const TrackRow& t, const std::string& platform);

struct OriginalPlan {
    int64_t header_bytes = 0;     // bytes [0, header_bytes) are sent first
    int64_t start_byte = 0;       // then [start_byte, end_byte)
    int64_t end_byte = 0;         // file size, or end of audio data when seeking
    int64_t total_bytes = 0;      // current file size
    int64_t actual_start_ms = 0;
    int64_t actual_start_frame = -1;   // the same place as a sample frame at the track's rate; -1 = only estimated (MP3 seek)
    bool exact = true;
};
// True when the file on disk still has the size and modification time that
// were indexed. A changed file is refused with "changed" until it is rescanned.
bool file_matches_index(const std::string& abs_path, const TrackRow& t);

bool plan_original(const std::string& abs_path, const TrackRow& t, int64_t start_ms, OriginalPlan& out, std::string& code);

using Sink = std::function<bool(const uint8_t*, size_t)>;
// Fire only after the first nonempty media write succeeds, not on stream.start.
inline Sink on_first_audio(Sink send, std::function<void()> started) {
    return [send = std::move(send), started = std::move(started), sent = false](const uint8_t* p, size_t n) mutable {
        if (!send(p, n)) return false;
        if (n && !sent) { sent = true; started(); }
        return true;
    };
}
// Both return the end reason: complete | cancelled | io_error | decode_error.
std::string stream_original(const std::string& abs_path, const OriginalPlan& p, const std::atomic<bool>& cancel, const Sink& sink, int64_t& bytes_out);
std::string stream_opus(const std::string& abs_path, const TrackRow& t, int bitrate_bps, int64_t start_ms,
                        const std::atomic<bool>& cancel, const Sink& sink, int64_t& bytes_out);

} // namespace fidenne
