// SPDX-License-Identifier: Apache-2.0
// Synthetic operations only. No kernel handles, IPC or process activity.
#include "core/admin_marker.hpp"
#include "core/admin_stop.hpp"
#include <cstdio>
#include <initializer_list>

using namespace fidenne::detail;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "marker failed at %d\n", __LINE__); return 1; } } while (0)

struct Ops {
    int output = 0, parent = 0;
    MarkerPipe pipe{&output, &parent, 9, true};
    std::string order, bytes;
    bool created = true, live = true, still_live = true, completed = true;
    bool full = true, closed = true, pending = false, event = false, valid = true;
    MarkerStart start = MarkerStart::Pending;
    int probes = 0;
    bool open() {
        order += 'O';
        event = created;
        return created;
    }
    bool matches(MarkerPipe p, uint32_t pid) {
        valid &= event && p.output == &output && p.parent == &parent && pid == 20;
        order += 'P';
        return ++probes == 1 ? live : still_live;
    }
    MarkerStart write(void* h, std::string_view data) {
        valid &= event && h == &output;
        order += 'W';
        bytes += data;
        pending = start == MarkerStart::Pending;
        return start;
    }
    bool completed_before_parent(void* h, int ms) {
        valid &= pending && h == &parent && ms == 5000;
        order += 'T';
        return completed;
    }
    void cancel_and_drain(void* h) {
        valid &= event && pending && h == &output;
        order += 'D';
        pending = false;
    }
    bool exact(void* h, size_t size) {
        valid &= event && h == &output && size == bytes.size();
        order += 'E';
        pending = false;
        return full;
    }
    bool close() {
        valid &= event && !pending;
        order += 'C';
        event = false;
        return closed;
    }
    bool done(std::string_view expected) const {
        return valid && !event && !pending && order == expected;
    }
    bool read_line(std::string& raw, size_t, int) {
        raw = R"({"cmd":"app.stop-if-idle"})";
        return true;
    }
    bool sole_request_from_live_parent() const { return true; }
    bool write_all(const void*, size_t, int) const { return true; }
};

bool prove(Ops& ops, bool success, bool unforced = true) {
    AdminStop child(20, 9);
    auto current = [] { return AdminAuthority{20, 9, {1, true, true, true, true, true, true, true, true, true, true}}; };
    auto parent = [](uint32_t pid) { return pid == 20; };
    child.receive(ops, current, parent, [](auto check) {
        return check() ? IdleReservation::Reserved : IdleReservation::Unknown;
    }, [] {});
    SupervisorCleanup cleanup{true, true, true, true, true, unforced};
    MarkerSink<Ops> sink(ops.pipe, ops);
    if (child.finish_to(cleanup, current, parent, sink) != success || sink.flush()) return false;
    cleanup.confirmed_unforced = true;
    MarkerSink<Ops> fresh(ops.pipe, ops);
    return !child.finish_to(cleanup, current, parent, fresh);
}

int main() {
    Ops ok, immediate, forced, stale, unknown, early, late, missing, error, canceled, partial, close_error;
    CHECK(prove(ok, true) && ok.done("OPWTEPC"));
    CHECK(ok.bytes == "{\"supervisorVersion\":1,\"cleanExit\":true}\n");
    immediate.start = MarkerStart::Complete;
    CHECK(prove(immediate, true) && immediate.done("OPWEPC") && immediate.bytes == ok.bytes);
    CHECK(prove(forced, false, false) && forced.done(""));
    stale.pipe.generation++;
    CHECK(prove(stale, false) && stale.done(""));
    unknown.pipe.verified_local_overlapped = false;
    CHECK(prove(unknown, false) && unknown.done(""));
    early.live = false;
    CHECK(prove(early, false) && early.done("OPC"));
    late.still_live = false;
    CHECK(prove(late, false) && late.done("OPWTEPC"));
    missing.created = false;
    CHECK(prove(missing, false) && missing.done("O"));
    error.start = MarkerStart::Failed;
    CHECK(prove(error, false) && error.done("OPWC"));
    // Timeout, parent death and wait error take the same path. Even if
    // cancellation loses the race, a terminal drain cannot turn it into success.
    canceled.completed = false;
    CHECK(prove(canceled, false) && canceled.done("OPWTDC") && canceled.bytes == ok.bytes);
    partial.full = false;
    CHECK(prove(partial, false) && partial.done("OPWTEC"));
    close_error.closed = false;
    CHECK(prove(close_error, false) && close_error.done("OPWTEPC"));
    Ops invalid;
    MarkerSink<Ops> sink(invalid.pipe, invalid);
    CHECK(!sink.stage(20, 9, ok.bytes + "\r") && !sink.stage(20, 9, ok.bytes));
    CHECK(!sink.flush() && invalid.done(""));
    return 0;
}
