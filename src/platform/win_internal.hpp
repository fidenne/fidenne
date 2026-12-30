// SPDX-License-Identifier: Apache-2.0
// Windows-only helpers shared by the *_win.cpp files of the platform layer.
// Not part of the public platform API.
#pragma once
#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>

#include <cstddef>
#include <string>
#include <vector>

#include "platform/io.hpp"

namespace fidenne::platform::win {

// The current process user's SID ("S-1-5-21-...") and its binary form.
bool user_sid(std::wstring& text, std::vector<uint8_t>* bin = nullptr);

// A security descriptor that gives only the current user full access and makes
// that user the owner; the DACL is protected (no inherited ACEs).
// kind: File, Dir (inheritable to children), Kernel (pipe, event: GENERIC_ALL).
enum class SdKind { File, Dir, Kernel };
class PrivateSa {
public:
    explicit PrivateSa(SdKind kind);
    ~PrivateSa();
    PrivateSa(const PrivateSa&) = delete;
    PrivateSa& operator=(const PrivateSa&) = delete;
    bool ok() const { return sd_ != nullptr; }
    SECURITY_ATTRIBUTES* get() { return ok() ? &sa_ : nullptr; }
private:
    PSECURITY_DESCRIPTOR sd_ = nullptr;
    SECURITY_ATTRIBUTES sa_{};
};

// DACL of the object behind `h` is protected, holds exactly one ACE, an allow
// ACE for the current user, and the owner is the current user.
bool handle_private_to_user(HANDLE h, SE_OBJECT_TYPE type);
// Owner of the object behind `h` is the current user.
bool handle_owner_is_user(HANDLE h, SE_OBJECT_TYPE type);

// Overlapped I/O on a handle opened with FILE_FLAG_OVERLAPPED. A timeout
// cancels the request and waits for the cancellation, so the buffer is never
// written after return. timeout_ms < 0 waits forever. `abort_ev` (optional)
// ends the wait like a timeout.
IoResult ov_read(HANDLE h, void* p, size_t n, size_t* got, int timeout_ms, HANDLE abort_ev = nullptr);
bool ov_write_all(HANDLE h, const void* p, size_t n, int timeout_ms, HANDLE abort_ev = nullptr);

} // namespace fidenne::platform::win

#endif
