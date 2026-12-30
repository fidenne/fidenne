// SPDX-License-Identifier: Apache-2.0
// In-memory ByteStream for fuzz targets: reads come from the input, writes are dropped.
#pragma once
#include "net/stream.hpp"
#include <cerrno>
#include <cstdint>
#include <cstring>

namespace fidenne {

class MemStream : public ByteStream {
public:
    MemStream(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    int read(void* out, size_t want) override {
        if (off_ >= n_) { errno = 0; return 0; }
        size_t k = want < n_ - off_ ? want : n_ - off_;
        std::memcpy(out, p_ + off_, k);
        off_ += k;
        return int(k);
    }
    bool write_all(const void*, size_t) override { return true; }
    size_t consumed() const { return off_; }

private:
    const uint8_t* p_;
    size_t n_, off_ = 0;
};

} // namespace fidenne
