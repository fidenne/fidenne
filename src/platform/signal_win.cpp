// SPDX-License-Identifier: Apache-2.0
// Windows stop requests: console control events and a user-only named event.
#if defined(_WIN32)

#include "platform/signal.hpp"
#include "platform/fspath.hpp"
#include "platform/win_internal.hpp"

#include <atomic>
#include <mutex>

namespace fidenne::platform {

namespace {
detail::StopCauses g_stop;
HANDLE g_local = nullptr;   // manual-reset: a stop was requested in this process
HANDLE g_named = nullptr;   // manual-reset: set by the supervising app
HANDLE g_done = nullptr;    // manual-reset: cleanup finished
HANDLE g_wake = nullptr;    // auto-reset: wakes wait_for_stop() without a stop
std::once_flag g_once;
std::mutex g_parent_mu;
DWORD g_parent_pid = 0;          // set only with the retained, successfully registered process handle
HANDLE g_parent_proc = nullptr;   // kept open until process exit
HANDLE g_parent_wait = nullptr;   // kept open until process exit

void signal_stop(detail::StopCause cause) {
    g_stop.record(cause);
    if (g_local) SetEvent(g_local);
}

VOID CALLBACK on_parent_exit(PVOID, BOOLEAN) { signal_stop(detail::StopCause::Parent); }

BOOL WINAPI on_ctrl(DWORD type) {
    signal_stop(detail::StopCause::Console);
    switch (type) {
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            // The process ends when this handler returns: give the main thread
            // time to withdraw the advertisement and close the databases.
            if (g_done) WaitForSingleObject(g_done, 4500);
            return TRUE;
        default:
            return TRUE;
    }
}
} // namespace

std::string stop_event_name(int64_t pid) { return "Local\\fidenne-core-stop-" + std::to_string(pid); }

bool stop_with_parent(int64_t pid) {
    if (pid <= 0 || pid > 4294967295LL) return false;
    std::lock_guard<std::mutex> g(g_parent_mu);
    if (g_parent_wait) return true;   // already watching a parent
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!h) return false;
    if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) { CloseHandle(h); return false; }
    HANDLE wait_handle = nullptr;
    if (!RegisterWaitForSingleObject(&wait_handle, h, on_parent_exit, nullptr, INFINITE, WT_EXECUTEONLYONCE)) {
        CloseHandle(h);
        return false;
    }
    g_parent_pid = static_cast<DWORD>(pid);
    g_parent_proc = h;
    g_parent_wait = wait_handle;
    return true;
}

bool detail::live_parent_matches(uint32_t client_pid) {
    std::unique_lock<std::mutex> g(g_parent_mu, std::try_to_lock);
    if (!g || !g_named || !g_local || WaitForSingleObject(g_named, 0) != WAIT_TIMEOUT) return false;
    // The original SYNCHRONIZE handle and its PID are immutable after registration.
    // Never reopen by PID or ask for more process access. WAIT_FAILED is not evidence.
    const bool registered = g_parent_wait && g_parent_proc;
    const bool live = registered && WaitForSingleObject(g_parent_proc, 0) == WAIT_TIMEOUT;
    return supervisor_parent_matches(g_parent_pid, client_pid, GetCurrentProcessId(), registered, live, g_stop.requested());
}

void detail::request_supervisor_stop() {
    signal_stop(StopCause::Supervisor);
}

bool detail::supervisor_cleanup_matches(uint32_t client_pid) {
    std::unique_lock<std::mutex> g(g_parent_mu, std::try_to_lock);
    if (!g || !g_local) return false;
    const bool registered = g_parent_wait && g_parent_proc;
    const bool live = registered && WaitForSingleObject(g_parent_proc, 0) == WAIT_TIMEOUT;
    // Even with a local stop pending, sample the named event again. Missing/failed is unknown.
    const bool clear = g_named && WaitForSingleObject(g_named, 0) == WAIT_TIMEOUT;
    return supervisor_parent_matches(g_parent_pid, client_pid, GetCurrentProcessId(), registered, live, false) &&
           g_stop.supervisor_only(clear);
}

void install_stop_handlers() {
    std::call_once(g_once, [] {
        g_local = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        std::wstring name;
        widen(stop_event_name(int64_t(GetCurrentProcessId())), name);
        win::PrivateSa sa(win::SdKind::Kernel);
        if (sa.ok()) {
            HANDLE h = CreateEventW(sa.get(), TRUE, FALSE, name.c_str());
            // An event of that name created earlier by someone else is not ours to trust.
            if (h && GetLastError() == ERROR_ALREADY_EXISTS && !win::handle_owner_is_user(h, SE_KERNEL_OBJECT)) {
                CloseHandle(h);
                h = nullptr;
            }
            g_named = h;
        }
        SetConsoleCtrlHandler(on_ctrl, TRUE);
    });
}

bool stop_requested() {
    if (g_stop.requested()) return true;
    if (g_named && WaitForSingleObject(g_named, 0) == WAIT_OBJECT_0) g_stop.record(detail::StopCause::Named);
    return g_stop.requested();
}

bool wait_for_stop(int timeout_ms) {
    if (stop_requested()) return true;
    HANDLE hs[3];
    DWORD n = 0;
    if (g_local) hs[n++] = g_local;
    if (g_named) hs[n++] = g_named;
    if (g_wake) hs[n++] = g_wake;
    if (n == 0) {
        Sleep(timeout_ms < 0 ? 10 : DWORD(timeout_ms));
        return stop_requested();
    }
    WaitForMultipleObjects(n, hs, FALSE, timeout_ms < 0 ? INFINITE : DWORD(timeout_ms));
    return stop_requested();
}

void wake_wait() {
    if (g_wake) SetEvent(g_wake);
}

void request_stop() {
    signal_stop(detail::StopCause::Program);
}

void stop_finished() {
    if (g_done) SetEvent(g_done);
}

} // namespace fidenne::platform

#endif
