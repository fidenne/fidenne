// SPDX-License-Identifier: GPL-3.0-only
// Artwork: thumbnail generation (worker side) and the LRU file cache under
// /config/art_cache (daemon side). Only images are cached, never audio.
#pragma once
#include "db.hpp"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace fidenne {

struct Thumbs {
    int width = 0, height = 0;               // original image size
    std::vector<uint8_t> jpeg256, jpeg1024;  // longest side <= 256 / 1024
};

// Decode (JPEG/PNG), downscale with an area average, encode JPEG.
std::optional<Thumbs> make_thumbs(const std::vector<uint8_t>& image);

class ArtCache {
public:
    ArtCache(Db& db, std::mutex& mu, std::string dir, int64_t cap_bytes) : db_(db), mu_(mu), dir_(std::move(dir)), cap_(cap_bytes) {}
    bool has(const std::string& hash);
    bool store(const std::string& hash, const std::string& mime, int w, int h,
               const std::vector<uint8_t>& t256, const std::vector<uint8_t>& t1024);
    // size: thumb_256 | full_1024
    std::optional<std::vector<uint8_t>> read(const std::string& hash, const std::string& size);
    void enforce_cap();
    void shrink_to(int64_t bytes);
    int64_t total_bytes();
    void set_cap(int64_t c) { cap_.store(c); }   // safe while other threads cache art (admin.settings)
private:
    Db& db_;
    std::mutex& mu_;
    std::string dir_;
    std::atomic<int64_t> cap_;
};

} // namespace fidenne
