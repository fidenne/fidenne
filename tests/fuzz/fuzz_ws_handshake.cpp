// SPDX-License-Identifier: Apache-2.0
// Fuzzes the HTTP upgrade parser. It runs on every new connection before any
// authentication, so it must reject anything malformed without crashing.
#include "mem_stream.hpp"
#include "net/ws.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fidenne::MemStream s(data, size);
    std::string path, proto;
    fidenne::WsConn::server_handshake(s, path, proto);
    return 0;
}
