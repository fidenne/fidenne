// SPDX-License-Identifier: Apache-2.0
// Wake-up channel (C-12): one byte makes the read end pollable; drain empties it.
#include "net/wake.hpp"
#include "common/log.hpp"

#ifdef _WIN32
#include <cstdint>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fidenne {

#ifdef _WIN32
namespace {
bool wake_win_socket(Socket& out, sockaddr_in& sa) {
    Socket s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == bad_socket) return false;
    sa = sockaddr_in{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(0x7f000001u);   // 127.0.0.1
    sa.sin_port = 0;
    if (::bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) { close_socket(s); return false; }
    int len = sizeof sa;
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len) != 0) { close_socket(s); return false; }
    out = s;
    return true;
}

bool wake_win_connect(Socket s, const sockaddr_in& peer) {
    return ::connect(s, reinterpret_cast<const sockaddr*>(&peer), sizeof peer) == 0;
}
} // namespace

WakeChannel::WakeChannel() {
    WSADATA wd{};
    const int wsa = ::WSAStartup(MAKEWORD(2, 2), &wd);
    if (wsa != 0) { log::warn("wake_channel_failed", {{"errno", int64_t(wsa)}}); return; }
    wsa_ = true;
    auto fail = [this] {
        if (recv_sock_ != bad_socket) { close_socket(recv_sock_); recv_sock_ = bad_socket; }
        if (send_sock_ != bad_socket) { close_socket(send_sock_); send_sock_ = bad_socket; }
        if (wsa_) { ::WSACleanup(); wsa_ = false; }
        log::warn("wake_channel_failed");
    };
    Socket a = bad_socket, b = bad_socket;
    sockaddr_in sa{}, sb{};
    if (!wake_win_socket(a, sa)) { fail(); return; }
    recv_sock_ = a;
    if (!wake_win_socket(b, sb)) { fail(); return; }
    send_sock_ = b;
    if (!wake_win_connect(a, sb) || !wake_win_connect(b, sa)) { fail(); return; }
    u_long one = 1;
    if (::ioctlsocket(a, FIONBIO, &one) != 0 || ::ioctlsocket(b, FIONBIO, &one) != 0) { fail(); return; }
}

WakeChannel::~WakeChannel() {
    if (recv_sock_ != bad_socket) { close_socket(recv_sock_); recv_sock_ = bad_socket; }
    if (send_sock_ != bad_socket) { close_socket(send_sock_); send_sock_ = bad_socket; }
    if (wsa_) { ::WSACleanup(); wsa_ = false; }
}

bool WakeChannel::ok() const { return recv_sock_ != bad_socket && send_sock_ != bad_socket; }

int WakeChannel::fd() const { return ok() ? int(recv_sock_) : -1; }

uintptr_t WakeChannel::native_fd() const { return uintptr_t(recv_sock_); }

void WakeChannel::wake() {
    if (send_sock_ == bad_socket) return;
    const char b = 1;
    (void)::send(send_sock_, &b, 1, 0);   // non-blocking; a full buffer is already a wake
}

void WakeChannel::drain() {
    if (recv_sock_ == bad_socket) return;
    char buf[512];
    for (;;) {
        int n = ::recv(recv_sock_, buf, int(sizeof buf), 0);
        if (n > 0) continue;
        if (n == SOCKET_ERROR && WSAGetLastError() == WSAEINTR) continue;
        break;   // WSAEWOULDBLOCK or <= 0
    }
}
#else
WakeChannel::WakeChannel() {
    int fds[2];
    if (::pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) {
        log::warn("wake_channel_failed", {{"errno", int64_t(errno)}});
        return;
    }
    r_ = fds[0];
    w_ = fds[1];
}

WakeChannel::~WakeChannel() {
    if (r_ >= 0) { ::close(r_); r_ = -1; }
    if (w_ >= 0) { ::close(w_); w_ = -1; }
}

bool WakeChannel::ok() const { return r_ >= 0 && w_ >= 0; }

int WakeChannel::fd() const { return r_; }

void WakeChannel::wake() {
    if (w_ < 0) return;
    const char b = 1;
    for (;;) {
        ssize_t n = ::write(w_, &b, 1);
        if (n == 1) return;
        if (n < 0 && errno == EINTR) continue;
        return;   // EAGAIN / EWOULDBLOCK: a full pipe is already a wake
    }
}

void WakeChannel::drain() {
    if (r_ < 0) return;
    char buf[512];
    for (;;) {
        ssize_t n = ::read(r_, buf, sizeof buf);
        if (n > 0) continue;
        if (n < 0 && errno == EINTR) continue;
        break;   // EAGAIN / EWOULDBLOCK or EOF
    }
}
#endif

} // namespace fidenne
