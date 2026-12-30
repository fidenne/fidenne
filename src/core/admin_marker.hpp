// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "supervisor_stop.hpp"
#include <cstdint>

namespace fidenne::detail {

// Borrowed until completion. Only the future local owner may assert provenance:
// exclusive server end of the preverified local-only OVERLAPPED stdout pipe,
// same retained parent process handle with query/synchronize access. No defaults
// from stdio, a request, environment or PID lookup.
struct MarkerPipe {
    void* output = nullptr;
    void* parent = nullptr;
    uint64_t generation = 0;
    bool verified_local_overlapped = false;
};

enum class MarkerStart { Failed, Complete, Pending };

// Serial, one use. Stage only immutable protocol bytes. Flush sends a single
// raw write and drains its completion, never FlushFileBuffers (which waits for
// peer reads without a deadline). Only the parent can prove receipt and EOF.
template<class Ops>
class MarkerSink {
public:
    MarkerSink(MarkerPipe pipe, Ops& ops) : pipe_(pipe), ops_(ops) {}
    MarkerSink(const MarkerSink&) = delete;
    MarkerSink& operator=(const MarkerSink&) = delete;

    bool stage(uint32_t pid, uint64_t generation, std::string_view bytes) {
        if (phase_ != Phase::Fresh || !pipe_.verified_local_overlapped ||
            !pipe_.output || !pipe_.parent || pipe_.output == pipe_.parent ||
            !pid || !generation || generation != pipe_.generation || bytes != SupervisorStop::marker) {
            phase_ = Phase::Spent;
            return false;
        }
        pid_ = pid;
        phase_ = Phase::Staged;
        return true;
    }

    bool flush() {
        const bool staged = phase_ == Phase::Staged;
        phase_ = Phase::Spent;
        if (!staged || !ops_.open()) return false;
        bool ok = false;
        if (ops_.matches(pipe_, pid_)) {
            auto result = ops_.write(pipe_.output, SupervisorStop::marker);
            if (result == MarkerStart::Pending) {
                if (!ops_.completed_before_parent(pipe_.parent, 5000)) {
                    ops_.cancel_and_drain(pipe_.output);
                    result = MarkerStart::Failed;
                }
            }
            ok = result != MarkerStart::Failed && ops_.exact(pipe_.output, SupervisorStop::marker.size()) &&
                 ops_.matches(pipe_, pid_);
        }
        return ops_.close() && ok;
    }

private:
    enum class Phase { Fresh, Staged, Spent };
    Phase phase_ = Phase::Fresh;
    const MarkerPipe pipe_;
    Ops& ops_;
    uint32_t pid_ = 0;
};

} // namespace fidenne::detail
