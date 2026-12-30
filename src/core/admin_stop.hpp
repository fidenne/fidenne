// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "supervisor_stop.hpp"
#include <cstdint>
#include <string>

namespace fidenne::detail {

// Issued only by the local owner. Never decode these values from a request.
struct AdminAuthority {
    uint32_t parent = 0;
    uint64_t generation = 0;
    SupervisorChecks checks{};
};

// One serial loop per pinned child. Dedicated path consumes even rejected lines.
// Observations under admission locks must be bounded, nonthrowing and local.
class AdminStop {
public:
    AdminStop(uint32_t parent, uint64_t generation) : parent_(parent), generation_(generation) {}

    template<class Pipe, class Current, class Parent, class Reserve, class Stop>
    void receive(Pipe& pipe, Current current, Parent live, Reserve reserve, Stop stop) {
        std::string raw;
        if (!pipe.read_line(raw, 4096, 5000)) return;
        state_.handle(raw, [&] {
            return pipe.sole_request_from_live_parent() && live(parent_);
        }, [&] {
            const auto now = current();
            return matches(now) ? now.checks : SupervisorChecks{};
        }, reserve, [&](std::string_view line) {
            return pipe.write_all(line.data(), line.size(), 5000);
        }, stop);
    }

    // Bind the dedicated marker pipe to this exact child, even when the owner
    // has since acquired another pipe to the same parent.
    template<class Current, class Cause, class Sink>
    bool finish_to(SupervisorCleanup cleanup, Current current, Cause supervisor_parent, Sink& sink) {
        return finalize(cleanup, current, supervisor_parent,
            [&](std::string_view bytes) { return sink.stage(parent_, generation_, bytes); },
            [&] { return sink.flush(); });
    }

    // After admin join and all cleanup. No exit-code inference. The service is
    // already down, so only durable authority checks can still be required.
    template<class Current, class Cause, class Write, class Flush>
    bool finalize(SupervisorCleanup cleanup, Current current, Cause supervisor_parent, Write write, Flush flush) {
        const auto now = current();
        const auto& c = now.checks;
        if (!matches(now) || c.version != 1 || !c.managed_windows_child ||
            !c.identity_and_registration_current || !c.consent_and_generation_current ||
            !c.protected_transport || !c.verified_network || !c.policy_and_settings_stable ||
            !c.management_allows_exit || !supervisor_parent(parent_)) cleanup.no_errors = false;
        const auto marker = state_.finish(cleanup);
        return !marker.empty() && write(marker) && flush();
    }

private:
    bool matches(const AdminAuthority& now) const {
        return parent_ && generation_ && now.parent == parent_ && now.generation == generation_;
    }
    const uint32_t parent_;
    const uint64_t generation_;
    SupervisorStop state_;
};

} // namespace fidenne::detail
