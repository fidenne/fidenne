// SPDX-License-Identifier: Apache-2.0
// Minimal byte stream the WebSocket layer reads and writes. TlsConn implements
// it for real connections; fuzz and unit tests feed it from memory.
#pragma once
#include <cstddef>

namespace fidenne {

class ByteStream {
public:
    virtual ~ByteStream() = default;
    // Bytes read, 0 on close, -1 on error or timeout (errno set).
    virtual int read(void* p, size_t n) = 0;
    virtual bool write_all(const void* p, size_t n) = 0;
};

} // namespace fidenne
