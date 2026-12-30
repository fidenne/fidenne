// SPDX-License-Identifier: Apache-2.0
// The exact-count rule of fcr_play_read, kept apart from the network so it
// can be tested on its own. It is the same rule as the Mac's feeder
// (CoreStreamFeeder in the app): the player declared `total` frames and asked
// to start at `start`; the Core's stream began at `actual` (a frame or packet
// boundary at or before `start`, or after it when the file has no finer
// boundary). Exactly total - start frames come out, then FCR_CLOSED.
#pragma once
#include "fidenne_core_runtime.h"
#include "fidenne_core_client.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace fcr {

struct Aligner {
    uint32_t channels = 0;
    uint32_t rate = 0;
    uint64_t drop = 0;        // decoded frames before the place asked for
    uint64_t pad_front = 0;   // silence before the first decoded frame
    uint64_t remaining = 0;   // frames still to hand out

    static Aligner make(uint32_t channels, uint32_t rate, uint64_t start, uint64_t actual, uint64_t total) {
        Aligner a;
        a.channels = channels;
        a.rate = rate;
        a.remaining = total > start ? total - start : 0;
        a.drop = start > actual ? start - actual : 0;
        a.pad_front = actual > start ? std::min(actual - start, a.remaining) : 0;
        return a;
    }

    // src(out, max, &got) -> fcc_status, as fcc_decoder_read_f32.
    // broke: the stream ended before its stream.end.
    template <class Read>
    int read(float* out, uint32_t max_frames, uint32_t* got, Read&& src, bool broke) {
        *got = 0;
        if (remaining == 0) return FCR_CLOSED;
        if (max_frames == 0) return FCR_AGAIN;
        const uint32_t want = uint32_t(std::min<uint64_t>(max_frames, remaining));
        if (pad_front > 0) {
            const uint32_t n = uint32_t(std::min<uint64_t>(want, pad_front));
            std::memset(out, 0, size_t(n) * channels * sizeof(float));
            pad_front -= n;
            remaining -= n;
            *got = n;
            return FCR_OK;
        }
        // A few rounds so a read that is all dropped frames does not look like "nothing yet".
        for (int round = 0; round < 64; ++round) {
            uint32_t g = 0;
            const uint32_t r = src(out, want, &g);
            if (r == FCC_OK && g > 0) {
                if (drop > 0) {
                    const uint32_t d = uint32_t(std::min<uint64_t>(g, drop));
                    drop -= d;
                    g -= d;
                    if (g > 0) std::memmove(out, out + size_t(d) * channels, size_t(g) * channels * sizeof(float));
                }
                if (g == 0) continue;
                g = uint32_t(std::min<uint64_t>(g, remaining));
                remaining -= g;
                *got = g;
                return FCR_OK;
            }
            if (r == FCC_OK || r == FCC_AGAIN) return FCR_AGAIN;
            if (r == FCC_ERR_CLOSED && !broke && remaining <= rate / 2) {
                // The decoder gave all the file had and the count came up a little short: silence to the end.
                std::memset(out, 0, size_t(want) * channels * sizeof(float));
                remaining -= want;
                *got = want;
                return FCR_OK;
            }
            return FCR_ERR_DECODE;
        }
        return FCR_AGAIN;
    }
};

} // namespace fcr
