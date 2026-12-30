// SPDX-License-Identifier: Apache-2.0
// Windows local admin channel: a user-only named pipe (see ipc.hpp).
#if defined(_WIN32)

#include "platform/ipc.hpp"
#include "platform/signal.hpp"
#include "platform/fspath.hpp"
#include "platform/proc.hpp"
#include "platform/win_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>

namespace fidenne::platform {

namespace {

constexpr DWORD kBuf = 64 * 1024;

bool valid_endpoint(const std::string& e) {
    if (e.empty() || e.size() > 200) return false;
    for (char c : e)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return false;
    return true;
}

std::wstring pipe_name(const std::string& endpoint) {
    std::wstring w;
    widen(endpoint, w);
    return L"\\\\.\\pipe\\" + w;
}

bool token_is_user(HANDLE tok) {
    DWORD len = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
    if (!len) return false;
    std::vector<uint8_t> buf(len);
    if (!GetTokenInformation(tok, TokenUser, buf.data(), len, &len)) return false;
    std::wstring t;
    std::vector<uint8_t> me;
    return win::user_sid(t, &me) && EqualSid(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, me.data());
}

// The connected client runs as the current user. Identification-level
// impersonation is enough to read its token; the process token is the fallback.
bool client_is_user(HANDLE pipe) {
    if (ImpersonateNamedPipeClient(pipe)) {
        HANDLE tok = nullptr;
        BOOL ok = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &tok);
        RevertToSelf();
        if (ok) {
            bool same = token_is_user(tok);
            CloseHandle(tok);
            return same;
        }
    }
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid)) return false;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    HANDLE tok = nullptr;
    bool same = OpenProcessToken(proc, TOKEN_QUERY, &tok) && token_is_user(tok);
    if (tok) CloseHandle(tok);
    CloseHandle(proc);
    return same;
}

} // namespace

// ---------------- IpcConn ----------------
struct IpcConn::Impl {
    HANDLE h = INVALID_HANDLE_VALUE;
    bool accepted_user = false;
    bool line_started = false;
    bool single_line = false;
};

IpcConn::IpcConn(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}
IpcConn::~IpcConn() { close(); }

void IpcConn::close() {
    // CloseHandle, not DisconnectNamedPipe: the peer can still read what was
    // written before the close.
    if (impl_ && impl_->h != INVALID_HANDLE_VALUE) { CloseHandle(impl_->h); impl_->h = INVALID_HANDLE_VALUE; }
}

IoResult IpcConn::read_some(void* p, size_t n, size_t* got, int timeout_ms) {
    *got = 0;
    impl_->line_started = true;
    impl_->single_line = false;
    if (impl_->h == INVALID_HANDLE_VALUE) return IoResult::Error;
    for (;;) {
        IoResult r = win::ov_read(impl_->h, p, n, got, timeout_ms);
        if (r == IoResult::Ok && *got == 0) continue;   // a zero-length write by the peer
        return r;
    }
}

bool IpcConn::write_all(const void* p, size_t n, int timeout_ms) {
    return impl_->h != INVALID_HANDLE_VALUE && win::ov_write_all(impl_->h, p, n, timeout_ms);
}

bool IpcConn::read_line(std::string& out, size_t max, int timeout_ms) {
    const bool first = !impl_->line_started;
    impl_->line_started = true;
    impl_->single_line = false;
    int64_t end = mono_now_ms() + timeout_ms;
    for (;;) {
        size_t nl = buf_.find('\n');
        if (nl != std::string::npos) {
            if (nl > max) return false;
            out = buf_.substr(0, nl);
            buf_.erase(0, nl + 1);
            impl_->single_line = first && buf_.empty();
            return true;
        }
        if (buf_.size() > max) return false;
        int left = int(std::max<int64_t>(0, end - mono_now_ms()));
        if (left == 0) return false;
        char tmp[4096];
        size_t got = 0;
        if (read_some(tmp, sizeof tmp, &got, left) != IoResult::Ok) return false;
        buf_.append(tmp, got);
    }
}

bool IpcConn::sole_request_from_live_parent() const {
    if (!impl_ || !impl_->accepted_user || !impl_->single_line || !buf_.empty() ||
        impl_->h == INVALID_HANDLE_VALUE) return false;
    ULONG pid = 0;
    DWORD queued = 0;
    return GetNamedPipeClientProcessId(impl_->h, &pid) &&
           PeekNamedPipe(impl_->h, nullptr, 0, nullptr, &queued, nullptr) && queued == 0 &&
           detail::live_parent_matches(pid);
}

// ---------------- IpcServer ----------------
struct IpcServer::Impl {
    std::wstring name;
    win::PrivateSa sa{win::SdKind::Kernel};
    std::mutex mu;                               // one accept() at a time
    HANDLE pending = INVALID_HANDLE_VALUE;       // instance waiting for the next client
    HANDLE stop_ev = nullptr;
    std::atomic<bool> closed{false};

    HANDLE instance(bool first) {
        return CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                PIPE_UNLIMITED_INSTANCES, kBuf, kBuf, 0, sa.get());
    }
};

IpcServer::IpcServer(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}

IpcServer::~IpcServer() {
    close();
    std::lock_guard<std::mutex> g(impl_->mu);
    if (impl_->pending != INVALID_HANDLE_VALUE) CloseHandle(impl_->pending);
    if (impl_->stop_ev) CloseHandle(impl_->stop_ev);
}

std::unique_ptr<IpcServer> IpcServer::listen(const std::string& endpoint, std::string* err) {
    auto fail = [&](const char* e) -> std::unique_ptr<IpcServer> { if (err) *err = e; return nullptr; };
    if (!valid_endpoint(endpoint)) return fail("path");
    auto impl = std::make_unique<Impl>();
    if (!impl->sa.ok()) return fail("security");
    impl->name = pipe_name(endpoint);
    impl->pending = impl->instance(true);
    if (impl->pending == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return fail(e == ERROR_ACCESS_DENIED || e == ERROR_PIPE_BUSY ? "name_taken" : "create_pipe");
    }
    impl->stop_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!impl->stop_ev) { CloseHandle(impl->pending); return fail("event"); }
    return std::unique_ptr<IpcServer>(new IpcServer(std::move(impl)));
}

std::unique_ptr<IpcConn> IpcServer::accept(int timeout_ms) {
    std::lock_guard<std::mutex> g(impl_->mu);
    ULONGLONG end = GetTickCount64() + ULONGLONG(timeout_ms < 0 ? 0 : timeout_ms);
    while (!impl_->closed) {
        if (impl_->pending == INVALID_HANDLE_VALUE) {
            impl_->pending = impl_->instance(false);
            if (impl_->pending == INVALID_HANDLE_VALUE) return nullptr;
        }
        DWORD left = INFINITE;
        if (timeout_ms >= 0) {
            ULONGLONG now = GetTickCount64();
            left = now >= end ? 0 : DWORD(end - now);
        }
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ov.hEvent) return nullptr;
        bool connected = false;
        if (ConnectNamedPipe(impl_->pending, &ov)) connected = true;
        else {
            DWORD e = GetLastError();
            if (e == ERROR_PIPE_CONNECTED) connected = true;
            else if (e == ERROR_IO_PENDING) {
                HANDLE hs[2] = {ov.hEvent, impl_->stop_ev};
                DWORD w = WaitForMultipleObjects(2, hs, FALSE, left);
                DWORD x = 0;
                if (w == WAIT_OBJECT_0) connected = GetOverlappedResult(impl_->pending, &ov, &x, FALSE) != 0;
                else {
                    CancelIoEx(impl_->pending, &ov);
                    connected = GetOverlappedResult(impl_->pending, &ov, &x, TRUE) != 0;   // raced with a client
                    if (!connected) { CloseHandle(ov.hEvent); return nullptr; }
                }
            } else if (e == ERROR_NO_DATA) {
                DisconnectNamedPipe(impl_->pending);   // the client came and went: reuse the instance
            } else {
                CloseHandle(impl_->pending);
                impl_->pending = INVALID_HANDLE_VALUE;
            }
        }
        CloseHandle(ov.hEvent);
        if (!connected) {
            if (timeout_ms >= 0 && GetTickCount64() >= end) return nullptr;
            continue;
        }
        HANDLE conn = impl_->pending;
        // The next instance exists before this one is handed out, so the pipe
        // name never lapses and cannot be taken over in between.
        impl_->pending = impl_->instance(false);
        if (!client_is_user(conn)) {
            DisconnectNamedPipe(conn);
            CloseHandle(conn);
            continue;
        }
        auto ci = std::make_unique<IpcConn::Impl>();
        ci->h = conn;
        ci->accepted_user = true;   // only after client_is_user(conn)
        return std::make_unique<IpcConn>(std::move(ci));
    }
    return nullptr;
}

void IpcServer::close() {
    if (impl_->closed.exchange(true)) return;
    SetEvent(impl_->stop_ev);
    // A pending accept() returns on the event and releases the lock; then the
    // last instance goes and the name disappears.
    std::lock_guard<std::mutex> g(impl_->mu);
    if (impl_->pending != INVALID_HANDLE_VALUE) { CloseHandle(impl_->pending); impl_->pending = INVALID_HANDLE_VALUE; }
}

bool IpcServer::endpoint_private() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    HANDLE h = impl_->pending;
    return h != INVALID_HANDLE_VALUE && win::handle_private_to_user(h, SE_KERNEL_OBJECT);
}

std::unique_ptr<IpcConn> ipc_connect(const std::string& endpoint, int timeout_ms, std::string* err) {
    auto fail = [&](const char* e) -> std::unique_ptr<IpcConn> { if (err) *err = e; return nullptr; };
    if (!valid_endpoint(endpoint)) return fail("path");
    std::wstring name = pipe_name(endpoint);
    ULONGLONG end = GetTickCount64() + ULONGLONG(std::max(0, timeout_ms));
    HANDLE h;
    for (;;) {
        // SECURITY_IDENTIFICATION: the server may identify us, never act as us.
        h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) return fail("not_running");
        if (e == ERROR_ACCESS_DENIED) return fail("access_denied");
        if (e != ERROR_PIPE_BUSY) return fail("connect");
        ULONGLONG now = GetTickCount64();
        if (now >= end) return fail("timeout");
        WaitNamedPipeW(name.c_str(), DWORD(std::min<ULONGLONG>(end - now, 1000)));
    }
    if (!win::handle_owner_is_user(h, SE_KERNEL_OBJECT)) { CloseHandle(h); return fail("untrusted_server"); }
    auto ci = std::make_unique<IpcConn::Impl>();
    ci->h = h;
    return std::make_unique<IpcConn>(std::move(ci));
}

std::string admin_endpoint(const std::string& config_dir) {
    std::wstring sid;
    win::user_sid(sid);
    std::wstring dir;
    widen(config_dir, dir);
    for (auto& c : dir) c = c == L'/' ? L'\\' : wchar_t(towlower(c));
    while (!dir.empty() && dir.back() == L'\\') dir.pop_back();
    std::wstring key = sid + L"|" + dir;
    uint64_t h = 1469598103934665603ULL;   // FNV-1a 64: a name, not a secret (the DACL protects the pipe)
    for (wchar_t c : key) {
        h ^= uint64_t(c);
        h *= 1099511628211ULL;
    }
    char buf[40];
    std::snprintf(buf, sizeof buf, "fidenne-core-admin-%016llx", static_cast<unsigned long long>(h));
    return buf;
}

} // namespace fidenne::platform

#endif
