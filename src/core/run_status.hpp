// SPDX-License-Identifier: GPL-3.0-only
// Local lifecycle evidence only. Never persist the run token, an identifier,
// exception text or a log. No signal handler or network access is involved.
#pragma once
#include "common/util.hpp"
#include "platform/fspath.hpp"
#include "json.hpp"

#include <atomic>
#include <string>

namespace fidenne {

class RunStatus {
public:
    // Called once by main, after startup succeeds and only with core.lock.
    // A session may already be open. Publish the immutable fields together.
    void begin(const std::string& config_dir) noexcept {
        try {
            path_ = config_dir + "/core.run";
            auto info = platform::stat_path(path_, false);
            if (info) {
                switch (read_marker(*info)) {
                    case 'C': previous_ = "clean"; break;
                    case 'F': previous_ = "forced"; break;
                    case 'R': previous_ = "unclean"; break;
                    default: return;    // leave an unrecognised file alone
                }
            }
            run_ = to_hex(random_bytes(16));
            active_.store(mark('R'));
        } catch (...) {
            // Optional evidence must never stop an otherwise usable Core.
        }
    }

    // Replace the running marker with a terminal state so that a first run
    // (no file) remains distinguishable from a confirmed clean shutdown.
    void finish(bool forced) noexcept {
        if (!active_.exchange(false)) return;
        try {
            auto info = platform::stat_path(path_, false);
            if (!info || read_marker(*info) != 'R') return;  // no longer our marker
            if (!mark(forced ? 'F' : 'C')) platform::remove_file(path_);
        } catch (...) {
            // Shutdown is best effort, including when the disk is full.
        }
    }

    nlohmann::json snapshot(bool scan_error, bool worker_restart, bool disk_low) const {
        if (!active_.load()) return nullptr;
        return {{"run", run_}, {"previous", previous_}, {"scan_error", scan_error},
                {"worker_restart", worker_restart}, {"disk_low", disk_low}};
    }

private:
    uint8_t read_marker(const platform::PathInfo& info) const {
        if (!info.is_regular || info.is_link || info.size != 1 || !platform::private_to_user(path_)) return 0;
        auto bytes = platform::read_file_bounded(path_, 1);
        return bytes && bytes->size() == 1 ? bytes->front() : 0;
    }
    bool mark(uint8_t value) const { return platform::write_file_atomic(path_, &value, 1, 0600); }
    std::atomic<bool> active_{false};
    std::string path_, run_;
    const char* previous_ = "unknown";
};

} // namespace fidenne
