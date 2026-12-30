// SPDX-License-Identifier: GPL-3.0-only
// Dormant local supervisor contract. No dispatch registration, transport or process operations.
// One instance per managed child. Serial admin loop; finish only after that loop has joined.
#pragma once
#include <string_view>

namespace fidenne::detail {

struct SupervisorChecks {
    int version = 0;
    bool managed_windows_child = false;
    bool fixed_profile_locked = false;
    bool serving_and_ready = false;
    bool identity_and_registration_current = false;
    bool consent_and_generation_current = false;
    bool protected_transport = false;
    bool verified_network = false;
    bool policy_and_settings_stable = false;
    bool management_allows_exit = false;
    bool no_prior_stop = false;

    bool complete() const {
        return version == 1 && managed_windows_child && fixed_profile_locked && serving_and_ready &&
               identity_and_registration_current && consent_and_generation_current && protected_transport &&
               verified_network && policy_and_settings_stable && management_allows_exit && no_prior_stop;
    }
};

struct SupervisorCleanup {
    bool supervisor_only = false;
    bool same_parent_still_alive = false;
    bool all_workers_joined = false;
    bool cleanup_complete = false;
    bool no_errors = false;
    bool confirmed_unforced = false;
};

enum class IdleReservation { Unknown, BusyStillServing, Reserved };

class SupervisorStop {
public:
    SupervisorStop() = default;
    SupervisorStop(const SupervisorStop&) = delete;
    SupervisorStop& operator=(const SupervisorStop&) = delete;

    // line is the unmodified result of Windows read_line (LF already consumed, CR retained).
    // peer must check this same accepted connection against the retained live parent.
    // reserve must call recheck under the admission lock immediately before deciding,
    // reject active/unconfirmed playback, streams, tickets, diagnostics, sessions and
    // pending authentication, and close all admission atomically on success. Only a
    // confirmed unchanged service may return BusyStillServing. No live dispatch.
    template<class Peer, class Current, class Reserve, class Reply, class Stop>
    void handle(std::string_view line, Peer peer, Current current, Reserve reserve, Reply reply, Stop stop) {
        if (phase_ != Phase::Open || line != R"({"cmd":"app.stop-if-idle"})") return;
        if (!current().complete() || !peer()) return;
        phase_ = Phase::Checking;
        bool checked = false;
        const auto result = reserve([&] {
            checked = current().complete() && peer();
            return checked;
        });
        if (!checked || result != IdleReservation::Reserved) {
            if (checked && result == IdleReservation::BusyStillServing && current().complete() && peer())
                reply("{\"ok\":false,\"error\":\"busy\"}\n");
            phase_ = Phase::Open;
            return;
        }
        // The admission lock has been released. The stop is irrevocable even if the
        // bounded, nonthrowing response writer reports failure. No second request.
        phase_ = Phase::Committed;
        acknowledged_ = reply("{\"ok\":true,\"stopping\":true}\n");
        stop();
        phase_ = Phase::Requested;
    }

    static constexpr std::string_view marker = "{\"supervisorVersion\":1,\"cleanExit\":true}\n";

    // Consume once. Future caller must write this exact line and flush stdout;
    // parent still requires independent pipe approval, both EOFs and actual exit 0.
    std::string_view finish(const SupervisorCleanup& cleanup) {
        const bool requested = phase_ == Phase::Requested;
        phase_ = Phase::Finished;
        if (!requested || !acknowledged_ || !cleanup.supervisor_only || !cleanup.same_parent_still_alive ||
            !cleanup.all_workers_joined || !cleanup.cleanup_complete || !cleanup.no_errors ||
            !cleanup.confirmed_unforced) return {};
        return marker;
    }

private:
    enum class Phase { Open, Checking, Committed, Requested, Finished };
    Phase phase_ = Phase::Open;
    bool acknowledged_ = false;
};

} // namespace fidenne::detail
