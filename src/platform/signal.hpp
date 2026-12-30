// SPDX-License-Identifier: Apache-2.0
// Stop requests for the daemon (C-08).
//
// POSIX: SIGINT / SIGTERM request a stop (self-pipe, async-signal-safe);
// SIGPIPE is ignored.
// Windows: console Ctrl+C / Ctrl+Break / close / logoff / shutdown request a
// stop; for close, logoff and shutdown the handler then waits (up to 4.5 s,
// inside the OS's 5 s budget) for stop_finished() so goodbyes and database
// closes complete. The supervising desktop app stops its sidecar gracefully by
// setting the named event stop_event_name(pid) ("Local\..."), which has a
// user-only DACL.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>

namespace fidenne::platform {

void install_stop_handlers();        // idempotent
bool stop_requested();
bool wait_for_stop(int timeout_ms);  // true once a stop was requested; may return early on wake_wait()
void wake_wait();                    // wakes a wait_for_stop() without requesting a stop
void request_stop();                 // programmatic (admin command, tests)
void stop_finished();                // cleanup done (Windows: releases a waiting close/shutdown handler)
// "Local\fidenne-core-stop-<pid>" on Windows; empty on POSIX.
std::string stop_event_name(int64_t pid);
// Stops this process (request_stop) when process pid ends. false: it is not running.
bool stop_with_parent(int64_t pid);
namespace detail {
enum class StopCause : unsigned { Console = 1, Parent = 2, Named = 4, Program = 8, Supervisor = 16 };
class StopCauses {
public:
    void record(StopCause cause) { bits_.fetch_or(static_cast<unsigned>(cause)); }
    bool requested() const { return bits_.load() != 0; }
    bool supervisor_only(bool named_event_confirmed_clear) const {
        return named_event_confirmed_clear && bits_.load() == static_cast<unsigned>(StopCause::Supervisor);
    }
private:
    std::atomic<unsigned> bits_{0};
};
inline bool supervisor_parent_matches(uint32_t registered_pid, uint32_t client_pid, uint32_t child_pid,
                                      bool registered_handle, bool still_live, bool stopping) {
    return registered_handle && still_live && !stopping && child_pid != 0 && client_pid != 0 &&
           registered_pid == client_pid && client_pid != child_pid;
}
#ifdef _WIN32
// Compare only with the original live process watched by stop_with_parent.
bool live_parent_matches(uint32_t client_pid);
// Dormant supervisor hooks. No admin registration or stdout markers.
void request_supervisor_stop();
bool supervisor_cleanup_matches(uint32_t client_pid);
#endif
}

} // namespace fidenne::platform
