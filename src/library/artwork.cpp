// SPDX-License-Identifier: GPL-3.0-only
#include "artwork.hpp"
#include "../common/log.hpp"
#include "../common/util.hpp"

#include "stb_image.h"
#include "stb_image_write.h"

#include <cmath>
#include "platform/files.hpp"
#ifndef _WIN32
#include <unistd.h>
#endif

namespace fidenne {

namespace {

std::vector<uint8_t> downscale(const uint8_t* src, int w, int h, int maxdim, int& ow, int& oh) {
    double s = std::max(w, h) > maxdim ? double(maxdim) / std::max(w, h) : 1.0;
    ow = std::max(1, int(std::lround(w * s)));
    oh = std::max(1, int(std::lround(h * s)));
    std::vector<uint8_t> out(size_t(ow) * size_t(oh) * 3);
    for (int y = 0; y < oh; ++y) {
        int y0 = int(int64_t(y) * h / oh), y1 = std::max(y0 + 1, int(int64_t(y + 1) * h / oh));
        for (int x = 0; x < ow; ++x) {
            int x0 = int(int64_t(x) * w / ow), x1 = std::max(x0 + 1, int(int64_t(x + 1) * w / ow));
            uint64_t acc[3] = {0, 0, 0}, n = 0;
            for (int yy = y0; yy < y1 && yy < h; ++yy)
                for (int xx = x0; xx < x1 && xx < w; ++xx) {
                    const uint8_t* p = src + (size_t(yy) * size_t(w) + size_t(xx)) * 3;
                    acc[0] += p[0]; acc[1] += p[1]; acc[2] += p[2]; ++n;
                }
            uint8_t* o = &out[(size_t(y) * size_t(ow) + size_t(x)) * 3];
            for (int c = 0; c < 3; ++c) o[c] = uint8_t(n ? acc[c] / n : 0);
        }
    }
    return out;
}

void sink(void* ctx, void* data, int size) {
    auto* v = static_cast<std::vector<uint8_t>*>(ctx);
    auto* p = static_cast<uint8_t*>(data);
    v->insert(v->end(), p, p + size);
}

std::vector<uint8_t> encode_jpeg(const std::vector<uint8_t>& rgb, int w, int h, size_t max_bytes) {
    for (int q : {85, 75, 60, 45}) {
        std::vector<uint8_t> out;
        if (!stbi_write_jpg_to_func(sink, &out, w, h, 3, rgb.data(), q)) return {};
        if (out.size() <= max_bytes) return out;
    }
    return {};
}

} // namespace

std::optional<Thumbs> make_thumbs(const std::vector<uint8_t>& image) {
    if (image.empty() || image.size() > (16u << 20)) return std::nullopt;
    int w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(image.data(), int(image.size()), &w, &h, &comp)) return std::nullopt;
    if (w <= 0 || h <= 0 || int64_t(w) * h > 40'000'000) return std::nullopt;   // decompression bomb guard
    uint8_t* px = stbi_load_from_memory(image.data(), int(image.size()), &w, &h, &comp, 3);
    if (!px) return std::nullopt;
    Thumbs t;
    t.width = w; t.height = h;
    int ow, oh;
    auto big = downscale(px, w, h, 1024, ow, oh);
    t.jpeg1024 = encode_jpeg(big, ow, oh, 2u << 20);
    auto thumbnail = downscale(big.data(), ow, oh, 256, ow, oh);
    t.jpeg256 = encode_jpeg(thumbnail, ow, oh, 2u << 20);
    stbi_image_free(px);
    if (t.jpeg256.empty() || t.jpeg1024.empty()) return std::nullopt;
    return t;
}

bool ArtCache::has(const std::string& hash) {
    std::lock_guard<std::mutex> g(mu_);
    Stmt s = db_.prep("SELECT cache_rel_path FROM artworks WHERE artwork_hash=?1");
    s.bind(1, hash);
    return s.step() && !s.text(0).empty();
}

bool ArtCache::store(const std::string& hash, const std::string& mime, int w, int h,
                     const std::vector<uint8_t>& t256, const std::vector<uint8_t>& t1024) {
    if (hash.size() != 64) return false;
    mkdirs(dir_, 0700);
    std::string sub = hash.substr(0, 2);
    mkdirs(dir_ + "/" + sub, 0700);
    std::string rel = sub + "/" + hash;
    if (!write_file_atomic(dir_ + "/" + rel + "_256.jpg", t256.data(), t256.size(), 0600)) return false;
    if (!write_file_atomic(dir_ + "/" + rel + "_1024.jpg", t1024.data(), t1024.size(), 0600)) return false;
    {
        std::lock_guard<std::mutex> g(mu_);
        Stmt s = db_.prep("INSERT INTO artworks(artwork_hash, mime_type, width, height, cache_rel_path, size_bytes, last_accessed_at) "
                          "VALUES(?1,?2,?3,?4,?5,?6,?7) ON CONFLICT(artwork_hash) DO UPDATE SET cache_rel_path=excluded.cache_rel_path, "
                          "size_bytes=excluded.size_bytes, last_accessed_at=excluded.last_accessed_at");
        s.bind(1, hash).bind(2, mime).bind(3, w).bind(4, h).bind(5, rel).bind(6, int64_t(t256.size() + t1024.size())).bind(7, now_unix_sec());
        s.step();
    }
    enforce_cap();
    return true;
}

std::optional<std::vector<uint8_t>> ArtCache::read(const std::string& hash, const std::string& size) {
    std::string rel;
    {
        std::lock_guard<std::mutex> g(mu_);
        Stmt s = db_.prep("SELECT cache_rel_path FROM artworks WHERE artwork_hash=?1");
        s.bind(1, hash);
        if (!s.step() || s.text(0).empty()) return std::nullopt;
        rel = s.text(0);
        Stmt u = db_.prep("UPDATE artworks SET last_accessed_at=?2 WHERE artwork_hash=?1");
        u.bind(1, hash).bind(2, now_unix_sec());
        u.step();
    }
    auto b = read_file_bounded(dir_ + "/" + rel + (size == "thumb_256" ? "_256.jpg" : "_1024.jpg"), 2u << 20);
    if (!b) return std::nullopt;
    return std::vector<uint8_t>(b->begin(), b->end());
}

int64_t ArtCache::total_bytes() {
    std::lock_guard<std::mutex> g(mu_);
    Stmt s = db_.prep("SELECT coalesce(sum(size_bytes),0) FROM artworks WHERE cache_rel_path<>''");
    return s.step() ? s.i64(0) : 0;
}

void ArtCache::enforce_cap() { shrink_to(cap_); }

void ArtCache::shrink_to(int64_t bytes) {
    int64_t total = total_bytes();
    int evicted = 0;
    while (total > bytes) {
        std::string hash, rel; int64_t sz = 0;
        {
            std::lock_guard<std::mutex> g(mu_);
            Stmt s = db_.prep("SELECT artwork_hash, cache_rel_path, size_bytes FROM artworks WHERE cache_rel_path<>'' ORDER BY last_accessed_at LIMIT 1");
            if (!s.step()) break;
            hash = s.text(0); rel = s.text(1); sz = s.i64(2);
            Stmt u = db_.prep("UPDATE artworks SET cache_rel_path='', size_bytes=0 WHERE artwork_hash=?1");
            u.bind(1, hash);
            u.step();
        }
        fileops::unlink((dir_ + "/" + rel + "_256.jpg").c_str());
        fileops::unlink((dir_ + "/" + rel + "_1024.jpg").c_str());
        total -= sz;
        ++evicted;
    }
    if (evicted) log::info("art_cache_evicted", {{"count", int64_t(evicted)}});
}

} // namespace fidenne
