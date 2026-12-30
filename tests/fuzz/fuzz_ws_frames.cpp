// SPDX-License-Identifier: Apache-2.0
// Fuzzes the WebSocket frame reader (length forms, masking, fragmentation,
// control frames). The first byte picks the server or client role.
#include "mem_stream.hpp"
#include "net/ws.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 1) return 0;
    bool server = (data[0] & 1) == 0;
    fidenne::MemStream s(data + 1, size - 1);
    fidenne::WsConn ws(s, server);
    std::string msg;
    for (int i = 0; i < 64; ++i) {
        auto op = ws.recv(msg, 64 * 1024);
        if (op != fidenne::WsConn::Op::Text && op != fidenne::WsConn::Op::Binary) break;
    }
    return 0;
}
