// SPDX-License-Identifier: Apache-2.0
#pragma once
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <cerrno>
#include <cstddef>
#include <climits>
using Socket = SOCKET;
constexpr Socket bad_socket = INVALID_SOCKET;
constexpr int SHUT_RDWR = SD_BOTH, SHUT_WR = SD_SEND, MSG_NOSIGNAL = 0;
inline void close_socket(Socket fd) { closesocket(fd); }
inline int socket_result(int r) {
    if (r == SOCKET_ERROR) {
        int e = WSAGetLastError();
        errno = e == WSAEINTR ? EINTR : e == WSAEWOULDBLOCK ? EAGAIN : EIO;
    }
    return r;
}
inline int poll(pollfd* p, size_t n, int ms) { return socket_result(WSAPoll(p, ULONG(n), ms)); }
inline int socket_recv(Socket fd, void* p, size_t n, int flags) {
    return socket_result(recv(fd, static_cast<char*>(p), int(n), flags));
}
inline int socket_send(Socket fd, const void* p, size_t n, int flags) {
    return socket_result(send(fd, static_cast<const char*>(p), int(n), flags));
}
inline bool nonblocking(Socket fd, u_long value) { return ioctlsocket(fd, FIONBIO, &value) == 0; }
#else
#include <sys/socket.h>
#include <unistd.h>
using Socket = int;
constexpr Socket bad_socket = -1;
inline void close_socket(Socket fd) { ::close(fd); }
inline ssize_t socket_recv(Socket fd, void* p, size_t n, int flags) { return ::recv(fd, p, n, flags); }
inline ssize_t socket_send(Socket fd, const void* p, size_t n, int flags) { return ::send(fd, p, n, flags); }
#endif
