// SPDX-License-Identifier: Apache-2.0
// POSIX local admin channel: unix stream socket, dir 0700, socket 0600, peer uid check.
#if !defined(_WIN32)

#include "platform/ipc.hpp"
#include "platform/fspath.hpp"
#include "platform/proc.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace fidenne::platform {

namespace {

#if defined(__linux__)
constexpr int kNoSigpipe = MSG_NOSIGNAL;
#else
constexpr int kNoSigpipe = 0;
#endif

bool fill_addr(const std::string& path, sockaddr_un& sa) {
    sa = sockaddr_un{};
    sa.sun_family = AF_UNIX;
    if (path.empty() || path.size() >= sizeof sa.sun_path) return false;
    std::memcpy(sa.sun_path, path.c_str(), path.size() + 1);
    return true;
}

int unix_socket() {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

bool peer_uid(int fd, uid_t& uid) {
#if defined(__linux__)
    struct ucred cr{};
    socklen_t len = sizeof cr;
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0) return false;
    uid = cr.uid;
    return true;
#else
    gid_t gid;
    return ::getpeereid(fd, &uid, &gid) == 0;
#endif
}

bool trusted_uid(uid_t u) { return u == ::geteuid() || u == 0; }

std::string dir_of(const std::string& p) {
    size_t s = p.rfind('/');
    return s == std::string::npos ? "." : (s == 0 ? "/" : p.substr(0, s));
}

} // namespace

// ---------------- IpcConn ----------------
struct IpcConn::Impl { int fd = -1; };

IpcConn::IpcConn(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}
IpcConn::~IpcConn() { close(); }

void IpcConn::close() {
    if (impl_ && impl_->fd >= 0) { ::close(impl_->fd); impl_->fd = -1; }
}

IoResult IpcConn::read_some(void* p, size_t n, size_t* got, int timeout_ms) {
    *got = 0;
    if (impl_->fd < 0) return IoResult::Error;
    int64_t end = mono_now_ms() + timeout_ms;
    for (;;) {
        int left = timeout_ms < 0 ? -1 : int(std::max<int64_t>(0, end - mono_now_ms()));
        struct pollfd pf{impl_->fd, POLLIN, 0};
        int pr = ::poll(&pf, 1, left);
        if (pr < 0 && errno == EINTR) continue;
        if (pr < 0) return IoResult::Error;
        if (pr == 0) return IoResult::Timeout;
        ssize_t r = ::recv(impl_->fd, p, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return IoResult::Error;
        if (r == 0) return IoResult::Eof;
        *got = size_t(r);
        return IoResult::Ok;
    }
}

bool IpcConn::write_all(const void* p, size_t n, int timeout_ms) {
    if (impl_->fd < 0) return false;
    int64_t end = mono_now_ms() + timeout_ms;
    size_t put = 0;
    while (put < n) {
        int left = timeout_ms < 0 ? -1 : int(std::max<int64_t>(0, end - mono_now_ms()));
        struct pollfd pf{impl_->fd, POLLOUT, 0};
        int pr = ::poll(&pf, 1, left);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) return false;
        ssize_t w = ::send(impl_->fd, static_cast<const char*>(p) + put, n - put, kNoSigpipe);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        put += size_t(w);
    }
    return true;
}

bool IpcConn::read_line(std::string& out, size_t max, int timeout_ms) {
    int64_t end = mono_now_ms() + timeout_ms;
    for (;;) {
        size_t nl = buf_.find('\n');
        if (nl != std::string::npos) {
            if (nl > max) return false;
            out = buf_.substr(0, nl);
            buf_.erase(0, nl + 1);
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

// ---------------- IpcServer ----------------
struct IpcServer::Impl {
    std::string path;
    int fd = -1;
    int wake[2] = {-1, -1};
    std::atomic<bool> closed{false};
};

IpcServer::IpcServer(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}

IpcServer::~IpcServer() {
    close();
    if (impl_->fd >= 0) ::close(impl_->fd);
    for (int fd : impl_->wake) if (fd >= 0) ::close(fd);
}

std::unique_ptr<IpcServer> IpcServer::listen(const std::string& endpoint, std::string* err) {
    auto fail = [&](const char* e) -> std::unique_ptr<IpcServer> { if (err) *err = e; return nullptr; };
    sockaddr_un sa{};
    if (!fill_addr(endpoint, sa)) return fail("path");
    std::string dir = dir_of(endpoint);
    mkdirs(dir, 0700);
    ::chmod(dir.c_str(), 0700);
    auto impl = std::make_unique<Impl>();
    impl->path = endpoint;
    impl->fd = unix_socket();
    if (impl->fd < 0) return fail("socket");
    auto bind_private = [&] {
        mode_t old = ::umask(0177);
        int r = ::bind(impl->fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
        int e = errno;
        ::umask(old);
        errno = e;
        return r;
    };
    int rc = bind_private();
    if (rc != 0 && errno == EADDRINUSE) {
        // A live server keeps its endpoint (it sees one empty connection from
        // this check); only a stale socket file is replaced.
        if (ipc_connect(endpoint, 200)) { ::close(impl->fd); return fail("name_taken"); }
        ::unlink(endpoint.c_str());
        rc = bind_private();
    }
    if (rc != 0) { ::close(impl->fd); return fail(errno == EADDRINUSE ? "name_taken" : "bind"); }
    ::chmod(endpoint.c_str(), 0600);
    if (::listen(impl->fd, 8) != 0) { ::close(impl->fd); ::unlink(endpoint.c_str()); return fail("listen"); }
    ::fcntl(impl->fd, F_SETFL, ::fcntl(impl->fd, F_GETFL) | O_NONBLOCK);
    if (::pipe(impl->wake) != 0) { ::close(impl->fd); ::unlink(endpoint.c_str()); return fail("pipe"); }
    for (int fd : impl->wake) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    return std::unique_ptr<IpcServer>(new IpcServer(std::move(impl)));
}

std::unique_ptr<IpcConn> IpcServer::accept(int timeout_ms) {
    int64_t end = mono_now_ms() + timeout_ms;
    while (!impl_->closed) {
        int left = timeout_ms < 0 ? -1 : int(std::max<int64_t>(0, end - mono_now_ms()));
        struct pollfd pf[2] = {{impl_->fd, POLLIN, 0}, {impl_->wake[0], POLLIN, 0}};
        int pr = ::poll(pf, 2, left);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0 || impl_->closed) return nullptr;
        if (!(pf[0].revents & POLLIN)) continue;
        int c = ::accept(impl_->fd, nullptr, nullptr);
        if (c < 0) continue;
        ::fcntl(c, F_SETFD, FD_CLOEXEC);
        uid_t u;
        if (!peer_uid(c, u) || !trusted_uid(u)) { ::close(c); continue; }
        auto ci = std::make_unique<IpcConn::Impl>();
        ci->fd = c;
        return std::make_unique<IpcConn>(std::move(ci));
    }
    return nullptr;
}

void IpcServer::close() {
    if (impl_->closed.exchange(true)) return;
    char b = 1;
    if (impl_->wake[1] >= 0) (void)!::write(impl_->wake[1], &b, 1);
    ::unlink(impl_->path.c_str());
}

bool IpcServer::endpoint_private() const {
    return private_to_user(impl_->path) && private_to_user(dir_of(impl_->path));
}

std::unique_ptr<IpcConn> ipc_connect(const std::string& endpoint, int timeout_ms, std::string* err) {
    (void)timeout_ms;   // a local connect completes or fails at once
    auto fail = [&](const char* e) -> std::unique_ptr<IpcConn> { if (err) *err = e; return nullptr; };
    sockaddr_un sa{};
    if (!fill_addr(endpoint, sa)) return fail("path");
    struct stat st{};
    if (::lstat(endpoint.c_str(), &st) != 0) return fail("not_running");
    if (!S_ISSOCK(st.st_mode) || !trusted_uid(st.st_uid)) return fail("untrusted_server");
    int fd = unix_socket();
    if (fd < 0) return fail("socket");
    int rc;
    do { rc = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa); } while (rc != 0 && errno == EINTR);
    if (rc != 0) { ::close(fd); return fail("not_running"); }
    uid_t u;
    if (!peer_uid(fd, u) || !trusted_uid(u)) { ::close(fd); return fail("untrusted_server"); }
    auto ci = std::make_unique<IpcConn::Impl>();
    ci->fd = fd;
    return std::make_unique<IpcConn>(std::move(ci));
}

std::string admin_endpoint(const std::string& config_dir) { return config_dir + "/run/admin.sock"; }

} // namespace fidenne::platform

#endif
