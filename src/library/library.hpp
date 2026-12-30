// SPDX-License-Identifier: GPL-3.0-only
// Read side of library.db used by the control plane. Paths never leave here
// except through TrackFile, which only the media plane uses to open a file.
#pragma once
#include "db.hpp"
#include "json.hpp"

#include <atomic>
#include <mutex>
#include <optional>
#include <string>

namespace fidenne {

using json = nlohmann::json;

struct TrackRow {
    std::string track_id, root_id, status, codec, seek_hint, artwork_hash;
    std::string rel_path;   // internal only
    std::string title, artist;
    int64_t file_size = 0, mtime_ns = 0, sample_rate_hz = 0, duration_ms = 0, audio_offset = 0, audio_bytes = 0;
    int bit_depth = 0, channels = 0, block_align = 0;
    bool is_lossless = false, is_dsd = false, is_float = false;
};

struct ArtworkRow { std::string hash, mime, cache_rel_path; int width = 0, height = 0; };

class Library {
public:
    explicit Library(Db& db, std::mutex& mu) : db_(db), mu_(mu) {}

    std::optional<TrackRow> track(const std::string& track_id);
    std::optional<std::string> root_path(const std::string& root_id);
    std::optional<ArtworkRow> artwork(const std::string& hash);
    void touch_artwork(const std::string& hash);

    // code is set to a refusal code on failure.
    std::optional<json> browse(const std::string& section, const std::string& id, const std::string& cursor, int limit, std::string& code);
    std::optional<json> search(const std::string& q, int limit, std::string& code);
    json track_json(const TrackRow& r);   // tags + format (no tiers)

    std::optional<json> playlist_list(const std::string& cursor, int limit, std::string& code);
    std::optional<std::string> playlist_create(const std::string& name, std::string& code);
    bool playlist_mutate(const std::string& pid, const std::string& op, const std::string& track_id, int64_t pos, std::string& code);

    // Counts every create and mutate that got as far as the library (saved or not): the daemon looks at the file after them.
    int64_t edits() const { return edits_; }

    json health_summary();
    int64_t track_count();

private:
    Db& db_;
    std::mutex& mu_;
    std::atomic<int64_t> edits_{0};
};

// Build a safe FTS5 MATCH expression from free text: each token quoted and
// prefix-matched. Returns empty when nothing searchable remains.
std::string fts_query_from_text(const std::string& q);
std::string encode_cursor(int64_t offset);
std::optional<int64_t> decode_cursor(const std::string& c);

} // namespace fidenne
