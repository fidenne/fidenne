// SPDX-License-Identifier: Apache-2.0
// No processes, IPC, persistent state or real stop calls.
#include "core/supervisor_stop.hpp"
#include "platform/signal.hpp"
#include <cstdio>
#include <string>

using namespace fidenne::detail;
#define REQUIRE(c) do { if (!(c)) { std::fprintf(stderr, "supervisor contract failed at %d\n", __LINE__); return 1; } } while (0)
constexpr std::string_view request = R"({"cmd":"app.stop-if-idle"})";
constexpr SupervisorCleanup clean{true, true, true, true, true, true};

struct Fixture {
    SupervisorStop state;
    SupervisorChecks checks{1, true, true, true, true, true, true, true, true, true, true};
    uint32_t parent = 20, peer = 20, child = 30;
    bool accepted = true, registered = true, alive = true, stopping = false;
    bool expires = false, withdraw = false, write_ok = true, skip_check = false;
    IdleReservation result = IdleReservation::Reserved;
    int probes = 0, replies = 0, stops = 0;
    std::string output;
    void run(std::string_view line = request) {
        state.handle(line, [&] {
            return accepted && fidenne::platform::detail::supervisor_parent_matches(
                parent, peer, child, registered, alive, stopping);
        }, [&] { return checks; }, [&](auto recheck) {
            ++probes;
            if (expires) alive = false;
            if (withdraw) checks.consent_and_generation_current = false;
            if (skip_check) return result;
            return recheck() ? result : IdleReservation::Unknown;
        }, [&](std::string_view text) {
            ++replies;
            output += text;
            return write_ok;
        }, [&] { ++stops; });
    }
    bool silent() const { return replies == 0 && stops == 0; }
};

int main() {
    using fidenne::platform::detail::StopCauses;
    using fidenne::platform::detail::StopCause;
    for (auto other : {StopCause::Program, StopCause::Parent, StopCause::Console, StopCause::Named}) {
        StopCauses first, last;
        REQUIRE(!first.requested() && !first.supervisor_only(true));
        first.record(StopCause::Supervisor);
        REQUIRE(first.requested() && first.supervisor_only(true) && !first.supervisor_only(false));
        first.record(other);
        last.record(other);
        REQUIRE(last.requested() && !last.supervisor_only(true));
        last.record(StopCause::Supervisor);
        REQUIRE(!first.supervisor_only(true) && !last.supervisor_only(true));
    }
    for (const std::string& bad : {std::string(), std::string(request) + "\r", std::string(request) + "\n",
                                  std::string(request) + std::string(1, '\0'), std::string(request) + std::string(request),
                                  std::string(R"({"cmd":"app.stop-if-idle","cmd":"app.stop-if-idle"})"),
                                  std::string(R"({"cmd":"app.stop-if-idle","extra":1})"),
                                  std::string(R"({"cmd": "app.stop-if-idle"})")}) {
        Fixture f;
        f.run(bad);
        REQUIRE(f.silent() && !f.probes);
    }
    for (int n = 0; n < 12; ++n) {
        Fixture f;
        switch (n) {
            case 0: f.accepted = false; break;
            case 1: f.peer++; break;
            case 2: f.alive = false; break;
            case 3: f.registered = false; break;
            case 4: f.child = f.parent; break;
            case 5: f.peer = f.parent = 0; break;
            case 6: f.stopping = true; break;
            case 7: f.expires = true; break;
            case 8: f.withdraw = true; break;
            case 9: f.skip_check = true; break;
            case 10: f.checks.version = 2; break;
            case 11: f.checks = {}; break;
        }
        f.run();
        REQUIRE(f.silent() && f.state.finish(clean).empty());
    }
    for (auto missing : {&SupervisorChecks::managed_windows_child, &SupervisorChecks::fixed_profile_locked,
                         &SupervisorChecks::serving_and_ready, &SupervisorChecks::identity_and_registration_current,
                         &SupervisorChecks::consent_and_generation_current, &SupervisorChecks::protected_transport,
                         &SupervisorChecks::verified_network, &SupervisorChecks::policy_and_settings_stable,
                         &SupervisorChecks::management_allows_exit, &SupervisorChecks::no_prior_stop}) {
        Fixture f;
        f.checks.*missing = false;
        f.run();
        REQUIRE(f.silent() && !f.probes);
    }
    Fixture unknown;
    unknown.result = IdleReservation::Unknown;
    unknown.run();
    REQUIRE(unknown.silent() && unknown.state.finish(clean).empty());
    Fixture busy;
    busy.result = IdleReservation::BusyStillServing;
    busy.run();
    REQUIRE(!busy.stops && busy.replies == 1 && busy.output == "{\"ok\":false,\"error\":\"busy\"}\n");
    REQUIRE(busy.state.finish(clean).empty());
    Fixture lost;
    lost.write_ok = false;
    lost.run();
    lost.run();
    REQUIRE(lost.replies == 1 && lost.stops == 1 && lost.probes == 1 && lost.state.finish(clean).empty());
    for (auto missing : {&SupervisorCleanup::supervisor_only, &SupervisorCleanup::same_parent_still_alive,
                         &SupervisorCleanup::all_workers_joined, &SupervisorCleanup::cleanup_complete,
                         &SupervisorCleanup::no_errors, &SupervisorCleanup::confirmed_unforced}) {
        Fixture f;
        f.run();
        auto incomplete = clean;
        incomplete.*missing = false;
        REQUIRE(f.state.finish(incomplete).empty() && f.state.finish(clean).empty());
    }
    Fixture ok;
    ok.run();
    ok.run();
    REQUIRE(ok.probes == 1 && ok.stops == 1 && ok.replies == 1);
    REQUIRE(ok.output == "{\"ok\":true,\"stopping\":true}\n");
    REQUIRE(ok.state.finish(clean) == "{\"supervisorVersion\":1,\"cleanExit\":true}\n");
    REQUIRE(ok.state.finish(clean).empty());
    return 0;
}
