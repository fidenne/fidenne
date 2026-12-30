// SPDX-License-Identifier: Apache-2.0
// RFC 6455 WebSocket over a ByteStream (TlsConn in production), written in-house (server and client roles).
#pragma once
#include "stream.hpp"
#include "../common/util.hpp"
#include <string>

namespace fidenne {

class WsConn {
public:
    enum class Op { Text, Binary, Close, Error, Timeout };

    WsConn(ByteStream& c, bool server) : c_(c), server_(server) {}

    // Server side: read the HTTP upgrade. Accepts only GET <path> with a
    // subprotocol that matches the path. Writes the 101 or an error reply.
    static bool server_handshake(ByteStream& c, std::string& path_out, std::string& proto_out);
    static bool client_handshake(ByteStream& c, const std::string& host, const std::string& path, const std::string& proto);

    bool send_text(const std::string& s) { return send_frame(0x1, s.data(), s.size()); }
    bool send_binary(const void* p, size_t n) { return send_frame(0x2, p, n); }
    bool send_close(uint16_t code);
    // Receives one complete message (handles ping/pong, fragmentation).
    Op recv(std::string& out, size_t max_len);

private:
    bool send_frame(uint8_t op, const void* p, size_t n);
    bool read_exact(void* p, size_t n);
    ByteStream& c_;
    bool server_;
    bool closed_ = false;
    bool timed_out_ = false;
};

} // namespace fidenne
