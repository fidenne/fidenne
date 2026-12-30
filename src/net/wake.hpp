// SPDX-License-Identifier: Apache-2.0
// Cross-platform wake-up channel for poll/accept/scan loops (C-12).
// POSIX: a non-blocking close-on-exec pipe. Windows: a connected pair of
// loopback UDP sockets (127.0.0.1, port 0), both non-blocking.
#pragma once
#include "net/socket.hpp"
#include <cstdint>

namespace fidenne {

class WakeChannel {
public:
    WakeChannel();
    ~WakeChannel();
    WakeChannel(const WakeChannel&) = delete;
    WakeChannel& operator=(const WakeChannel&) = delete;
    bool ok() const;
    int fd() const;
#ifdef _WIN32
    uintptr_t native_fd() const;
#endif
    void wake();
    void drain();
private:
#ifdef _WIN32
    Socket recv_sock_ = bad_socket;
    Socket send_sock_ = bad_socket;
    bool wsa_ = false;
#else
    int r_ = -1;
    int w_ = -1;
#endif
};

} // namespace fidenne
