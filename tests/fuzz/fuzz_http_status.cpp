// SPDX-License-Identifier: Apache-2.0
// Fuzzes the LAN status page request parser. It answers any peer that is not speaking TLS before any
// authentication, so every byte string must produce exactly one well-formed response and no crash.
#include "mem_stream.hpp"
#include "net/http_status.hpp"

#include <cstdlib>
#include <string>

namespace {
struct Sink : fidenne::ByteStream {
    std::string got;
    int read(void*, size_t) override { return 0; }
    bool write_all(const void* p, size_t n) override { got.append(static_cast<const char*>(p), n); return true; }
};
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fidenne::MemStream in(data, size);
    Sink out;
    fidenne::StatusDoc d;
    d.name = "FIDENNE Core";
    d.version = "0.2.0";
    d.state = "ready";
    int st = fidenne::serve_http_status(in, out, [&] { return d; });
    if (st != 200 && st != 400 && st != 404 && st != 405) std::abort();
    if (out.got.rfind("HTTP/1.1 ", 0) != 0 || out.got.find("\r\n\r\n") == std::string::npos) std::abort();
    if (st != 200 && out.got.size() > 1024) std::abort();
    return 0;
}
