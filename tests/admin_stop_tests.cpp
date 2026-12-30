// SPDX-License-Identifier: Apache-2.0
// Synthetic local observations only. No live IPC, process or stdout marker.
#include "core/admin_stop.hpp"
#include <cstdio>
#include <initializer_list>

using namespace fidenne::detail;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "admin stop failed at %d\n", __LINE__); return 1; } } while (0)

struct Fixture {
    AdminStop child{20, 9};
    AdminAuthority now{20, 9, {1, true, true, true, true, true, true, true, true, true, true}};
    SupervisorCleanup cleanup{true, true, true, true, true, true};
    std::string line = R"({"cmd":"app.stop-if-idle"})", reply, marker, order;
    bool complete = true, sole = true, parent = true, cause = true, acknowledged = true;
    bool written = true, flushed = true;
    IdleReservation result = IdleReservation::Reserved;
    bool read_line(std::string& raw, size_t limit, int timeout) {
        raw = line;
        return complete && limit == 4096 && timeout == 5000;
    }
    bool sole_request_from_live_parent() const { return sole; }
    bool write_all(const void* p, size_t n, int timeout) {
        order += 'R';
        reply.append(static_cast<const char*>(p), n);
        return acknowledged && timeout == 5000;
    }
    void run(void (*change)(Fixture&) = nullptr) {
        child.receive(*this, [&] { return now; }, [&](uint32_t pid) { return parent && pid == 20; },
            [&](auto recheck) {
                order += '[';
                if (change) change(*this);
                const bool ok = recheck();
                order += ']';
                return ok ? result : IdleReservation::Unknown;
            }, [&] { order += 'S'; });
    }
    bool finish() {
        return child.finalize(cleanup, [&] { return now; }, [&](uint32_t pid) {
            return parent && cause && pid == 20;
        }, [&](std::string_view text) {
            marker += text;
            order += 'M';
            return written;
        }, [&] { order += 'F'; return flushed; });
    }
};

int main() {
    using Change = void (*)(Fixture&);
    const Change changes[] = {
        [](Fixture& f) { ++f.now.generation; },
        [](Fixture& f) { ++f.now.parent; },
        [](Fixture& f) { f.now.checks.consent_and_generation_current = false; },
        [](Fixture& f) { f.now.checks.identity_and_registration_current = false; },
        [](Fixture& f) { f.parent = false; },
        [](Fixture& f) { f.now.checks.policy_and_settings_stable = false; }
    };
    for (auto change : changes) {
        Fixture before, during, after;
        change(before);
        before.run();
        CHECK(before.order.empty());
        during.run(change);
        CHECK(during.order == "[]");
        after.run();
        change(after);
        CHECK(!after.finish() && after.order == "[]RS");
    }
    Fixture truncated, extra, cr, lost, busy, forced, competing, partial, flush, ok;
    truncated.complete = false;
    truncated.run();
    extra.run([](Fixture& f) { f.sole = false; });
    cr.line += '\r';
    cr.run();
    CHECK(truncated.order.empty() && cr.order.empty() && extra.order == "[]");
    busy.result = IdleReservation::BusyStillServing;
    busy.run();
    CHECK(busy.order == "[]R" && busy.reply == "{\"ok\":false,\"error\":\"busy\"}\n" && !busy.finish());
    lost.acknowledged = false;
    lost.run();
    lost.run();
    CHECK(!lost.finish() && lost.order == "[]RS");
    forced.run();
    forced.cleanup.confirmed_unforced = false; // forced cleanup may still return exit 0
    CHECK(!forced.finish());
    forced.cleanup.confirmed_unforced = true;
    CHECK(!forced.finish() && forced.order == "[]RS");
    competing.run();
    competing.cause = false;
    CHECK(!competing.finish() && competing.order == "[]RS");
    partial.run();
    partial.written = false;
    CHECK(!partial.finish() && !partial.finish() && partial.order == "[]RSM");
    flush.run();
    flush.flushed = false;
    CHECK(!flush.finish() && !flush.finish() && flush.order == "[]RSMF");
    ok.run();
    ok.run();
    CHECK(ok.finish() && !ok.finish() && ok.order == "[]RSMF");
    CHECK(ok.reply == "{\"ok\":true,\"stopping\":true}\n");
    CHECK(ok.marker == "{\"supervisorVersion\":1,\"cleanExit\":true}\n");
    return 0;
}
