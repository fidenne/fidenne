// SPDX-License-Identifier: Apache-2.0
// Local admin channel (C-08). Never reachable from the network.
//
// POSIX: a unix stream socket at `endpoint` (a path). Its directory is created
// 0700, the socket is 0600, and a peer whose uid is neither ours nor root is
// refused (SO_PEERCRED / getpeereid).
// Windows: the named pipe \\.\pipe\<endpoint>. The pipe has a protected DACL
// with one ACE for the current user, rejects remote clients, and is created
// with FILE_FLAG_FIRST_PIPE_INSTANCE, so a pipe of that name squatted by
// someone else makes listen() fail instead of silently sharing it. A new
// instance is created before a connected one is handed out, so the name never
// lapses. The server checks the client's user (identification-level token);
// the client connects with SECURITY_IDENTIFICATION (the server cannot act as
// it) and refuses a pipe whose owner is not the current user.
#pragma once
#include <memory>
#include <string>

#include "platform/io.hpp"

namespace fidenne::platform {

class IpcConn {
public:
    ~IpcConn();
    IpcConn(const IpcConn&) = delete;
    IpcConn& operator=(const IpcConn&) = delete;
    // Up to n bytes. Ok with *got > 0, Eof when the peer closed.
    IoResult read_some(void* p, size_t n, size_t* got, int timeout_ms);
    bool write_all(const void* p, size_t n, int timeout_ms);
    // One '\n'-terminated line (the newline is not stored). False on timeout,
    // EOF before the newline, or more than `max` bytes.
    bool read_line(std::string& out, size_t max, int timeout_ms);
#ifdef _WIN32
    // Server side only, immediately after the one request line. No caller-supplied PID.
    bool sole_request_from_live_parent() const;
#endif
    void close();
    struct Impl;
    explicit IpcConn(std::unique_ptr<Impl> i);
private:
    std::unique_ptr<Impl> impl_;
    std::string buf_;   // bytes read past the last line
};

class IpcServer {
public:
    // nullptr on failure; *err is "name_taken" when the endpoint already exists
    // and belongs to a live server (or to someone else).
    static std::unique_ptr<IpcServer> listen(const std::string& endpoint, std::string* err = nullptr);
    ~IpcServer();
    IpcServer(const IpcServer&) = delete;
    IpcServer& operator=(const IpcServer&) = delete;
    // A connected, verified client, or nullptr on timeout / after close().
    std::unique_ptr<IpcConn> accept(int timeout_ms);
    // Wakes a pending accept() and removes the endpoint. Thread-safe, idempotent.
    void close();
    // Test hook: the endpoint is private to the current user (socket mode /
    // pipe DACL as described above).
    bool endpoint_private() const;
    struct Impl;
    explicit IpcServer(std::unique_ptr<Impl> i);
private:
    std::unique_ptr<Impl> impl_;
};

std::unique_ptr<IpcConn> ipc_connect(const std::string& endpoint, int timeout_ms, std::string* err = nullptr);

// Admin endpoint for a config dir: POSIX "<config_dir>/run/admin.sock";
// Windows "fidenne-core-admin-<16 hex>" derived from the user SID and the
// config dir, so two users (or two Cores of one user) never collide.
std::string admin_endpoint(const std::string& config_dir);

} // namespace fidenne::platform
