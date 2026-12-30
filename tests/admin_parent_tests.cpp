// SPDX-License-Identifier: Apache-2.0
// Mock handles only. No live process, IPC, or watcher.
#include "core/admin_parent.hpp"
#include <cstdio>

using namespace fidenne::detail;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "parent failed at %d\n", __LINE__); return 1; } } while (0)

struct Fixture {
    int watched{}, approved{}, copy{};
    ParentRegistration registration{&watched, &approved, 20, 9};
    ParentStatus status{20, 9, true, false, false};
    uint32_t child = 30, query = 20;
    bool same_object = true, same_copy = true, sync = true, watching = true;
    bool duplicate = true, copied_query = true, copied_sync = true, close_ok = true;
    bool use_ok = true, valid = true, held = false;
    int attempts = 0, uses = 0, closes = 0;
    void (*after_copy)(Fixture&) = nullptr;
    void (*during)(Fixture&) = nullptr;
    uint32_t self() const { return child; }
    bool same(void* w, void* h) {
        valid &= w == &watched && (h == &approved || (held && h == &copy));
        return h == &approved ? same_object : same_copy;
    }
    uint32_t pid(void* h) const { return h == &approved || copied_query ? query : 0; }
    bool alive(void* h) const { return h == &watched ? watching : h == &approved ? sync : copied_sync; }
    void* restrict_copy(void* h) {
        valid &= h == &approved && !held;
        ++attempts;
        held = duplicate;
        if (after_copy) after_copy(*this);
        return held ? &copy : nullptr;
    }
    bool release(void* h) {
        valid &= held && h == &copy;
        held = false;
        ++closes;
        return close_ok;
    }
    bool prove(bool expected, int copies, int loans, int releases) {
        ParentLoan loan(registration);
        auto current = [&] { return status; };
        auto use = [&](void* h, uint64_t generation) {
            ++uses;
            valid &= held && h == &copy && generation == 9;
            if (during) during(*this);
            return use_ok;
        };
        if (loan.run(*this, current, use) != expected) return false;
        status = {20, 9, true, false, false};
        return !loan.run(*this, current, use) && valid && !held &&
               attempts == copies && uses == loans && closes == releases;
    }
};

int main() {
    using Change = void (*)(Fixture&);
    const Change reject[] = {
        [](Fixture& f) { f.registration = {}; },
        [](Fixture& f) { f.registration.approved = nullptr; },
        [](Fixture& f) { f.registration.watched = nullptr; },
        [](Fixture& f) { f.registration.generation = 0; },
        [](Fixture& f) { f.child = 20; },
        [](Fixture& f) { f.same_object = false; },
        [](Fixture& f) { f.query = 0; }, // synchronize-only original
        [](Fixture& f) { f.query = 21; },
        [](Fixture& f) { f.sync = false; },
        [](Fixture& f) { f.watching = false; }
    };
    for (auto change : reject) {
        Fixture f;
        change(f);
        CHECK(f.prove(false, 0, 0, 0));
    }
    const Change revoke[] = {
        [](Fixture& f) { f.status = {}; },
        [](Fixture& f) { ++f.status.pid; },
        [](Fixture& f) { ++f.status.generation; },
        [](Fixture& f) { f.status.approved = false; },
        [](Fixture& f) { f.status.canceled = true; },
        [](Fixture& f) { f.status.closing = true; },
        [](Fixture& f) { f.watching = false; }
    };
    for (auto change : revoke) {
        Fixture before, acquired, during;
        change(before);
        CHECK(before.prove(false, 0, 0, 0));
        acquired.after_copy = change;
        CHECK(acquired.prove(false, 1, 0, 1));
        during.during = change;
        CHECK(during.prove(false, 1, 1, 1));
    }
    Fixture ok, failed, changed, no_query, no_sync, canceled, close;
    CHECK(ok.prove(true, 1, 1, 1));
    failed.duplicate = false;
    CHECK(failed.prove(false, 1, 0, 0));
    changed.same_copy = false;
    CHECK(changed.prove(false, 1, 0, 1));
    no_query.copied_query = false;
    CHECK(no_query.prove(false, 1, 0, 1));
    no_sync.copied_sync = false;
    CHECK(no_sync.prove(false, 1, 0, 1));
    canceled.use_ok = false;
    CHECK(canceled.prove(false, 1, 1, 1));
    close.close_ok = false;
    CHECK(close.prove(false, 1, 1, 1));
    return 0;
}
