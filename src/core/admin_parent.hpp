// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>

namespace fidenne::detail {

// Private local registration, never obtained from request fields. The owner
// holds BOTH original handles stable until return. The existing watcher can
// remain synchronize-only. The other handle must already permit PID queries.
struct ParentRegistration {
    void* watched = nullptr;
    void* approved = nullptr;
    uint32_t pid = 0;
    uint64_t generation = 0;
};

struct ParentStatus {
    uint32_t pid = 0;
    uint64_t generation = 0;
    bool approved = false;
    bool canceled = true;
    bool closing = true;
};

// Serial, single-use. Probes must be nonthrowing local snapshots. The consumer
// borrows the reduced duplicate only during its synchronous call, including
// any cancellation drain. Never retains it or closes it. Failure is terminal.
class ParentLoan {
public:
    explicit ParentLoan(ParentRegistration registration) : pinned_(registration) {}
    ParentLoan(const ParentLoan&) = delete;
    ParentLoan& operator=(const ParentLoan&) = delete;

    template<class Ops, class Current, class Use>
    bool run(Ops& ops, Current current, Use use) {
        if (spent_) return false;
        spent_ = true;
        if (!pinned_.watched || !pinned_.approved || !pinned_.pid || !pinned_.generation ||
            pinned_.pid == ops.self()) return false;
        auto authorized = [&] {
            const auto now = current();
            return now.pid == pinned_.pid && now.generation == pinned_.generation &&
                   now.approved && !now.canceled && !now.closing;
        };
        // Verify existing rights before requesting a restricted duplicate.
        auto valid = [&](void* handle) {
            return ops.same(pinned_.watched, handle) && ops.pid(handle) == pinned_.pid &&
                   ops.alive(pinned_.watched) && ops.alive(handle) && authorized();
        };
        if (!authorized() || !valid(pinned_.approved)) return false;
        void* const copy = ops.restrict_copy(pinned_.approved);
        if (!copy) return false;
        struct Guard {
            Ops& ops;
            void* handle;
            ~Guard() { if (handle) ops.release(handle); }
        } guard{ops, copy};
        const bool ok = valid(copy) && use(copy, pinned_.generation) && valid(copy);
        guard.handle = nullptr;
        return ops.release(copy) && ok;
    }

private:
    const ParentRegistration pinned_;
    bool spent_ = false;
};

#ifdef _WIN32
using ParentProbe = ParentStatus (*)() noexcept;
using ParentUse = bool (*)(void*, uint64_t) noexcept;
bool with_verified_parent(ParentLoan&, ParentProbe, ParentUse);
#endif

} // namespace fidenne::detail
