// SPDX-License-Identifier: GPL-3.0-only
#include "admin_parent.hpp"
#include "platform/win_internal.hpp"

namespace fidenne::detail {
namespace {
struct ParentOps {
    uint32_t self() const noexcept { return GetCurrentProcessId(); }
    bool same(HANDLE watched, HANDLE approved) const noexcept {
        return CompareObjectHandles(watched, approved) != FALSE;
    }
    uint32_t pid(HANDLE h) const noexcept { return GetProcessId(h); }
    bool alive(HANDLE h) const noexcept { return WaitForSingleObject(h, 0) == WAIT_TIMEOUT; }
    HANDLE restrict_copy(HANDLE h) const noexcept {
        HANDLE copy = nullptr;
        const HANDLE process = GetCurrentProcess();
        if (!DuplicateHandle(process, h, process, &copy, PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                             FALSE, 0)) return nullptr;
        return copy;
    }
    bool release(HANDLE h) const noexcept { return CloseHandle(h) != FALSE; }
};
} // namespace

bool with_verified_parent(ParentLoan& loan, ParentProbe current, ParentUse use) {
    ParentOps ops;
    return loan.run(ops, [&] { return current && use ? current() : ParentStatus{}; },
                    [&](void* handle, uint64_t generation) { return use(handle, generation); });
}

} // namespace fidenne::detail
