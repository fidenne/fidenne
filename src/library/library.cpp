// SPDX-License-Identifier: GPL-3.0-only
#include "library.hpp"
#include "../common/log.hpp"
#include "../common/util.hpp"

#include <algorithm>

namespace fidenne {

namespace {

const char* kTrackCols =
    "track_id, root_id, rel_path, status, codec, seek_hint, artwork_hash, file_size, sample_rate_hz, duration_ms, "
    "audio_offset, audio_bytes, bit_depth, channels, block_align, is_lossless, is_dsd, is_float, "
    "title, artist, album, album_artist, disc_no, track_no, year, album_id, artist_id, credits, musicbrainz_id, isrc, mtime_ns";

TrackRow row_from(Stmt& s) {
    TrackRow r;
    r.track_id = s.text(0); r.root_id = s.text(1); r.rel_path = s.blob(2); r.status = s.text(3); r.codec = s.text(4);
    r.seek_hint = s.text(5); r.artwork_hash = s.text(6); r.file_size = s.i64(7); r.sample_rate_hz = s.i64(8);
    r.duration_ms = s.i64(9); r.audio_offset = s.i64(10); r.audio_bytes = s.i64(11); r.bit_depth = int(s.i64(12));
    r.channels = int(s.i64(13)); r.block_align = int(s.i64(14)); r.is_lossless = s.i64(15); r.is_dsd = s.i64(16);
    r.is_float = s.i64(17);
    r.title = s.text(18); r.artist = s.text(19);
    r.mtime_ns = s.i64(30);
    return r;
}

json item_from(Stmt& s) {
    json j;
    j["track_id"] = s.text(0);
    j["status"] = s.text(3);
    j["title"] = s.text(18); j["artist"] = s.text(19); j["album"] = s.text(20); j["album_artist"] = s.text(21);
    j["disc_no"] = s.i64(22); j["track_no"] = s.i64(23); j["year"] = s.text(24);
    j["album_id"] = s.text(25); j["artist_id"] = s.text(26);
    j["duration_ms"] = s.i64(9);
    j["format"] = {{"codec", s.text(4)}, {"sample_rate_hz", s.i64(8)}, {"bit_depth", s.i64(12)},
                   {"channels", s.i64(13)}, {"is_lossless", s.i64(15) != 0}, {"is_dsd", s.i64(16) != 0}};
    j["artwork_hash"] = s.text(6);
    return j;
}

// A saved playlist is on the disk before "ok" is said (Db::wait_for_disk). Nothing else is worth the wait.
struct WaitForDisk {
    Db& db;
    explicit WaitForDisk(Db& d) : db(d) { db.wait_for_disk(true); }
    ~WaitForDisk() { db.wait_for_disk(false); }
};

bool valid_opaque_id(const std::string& id) {
    if (id.empty() || id.size() > 40) return false;
    for (char c : id) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'))) return false;
    return true;
}

} // namespace

std::string encode_cursor(int64_t offset) {
    std::string s = "o" + std::to_string(offset);
    return base64url(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}
std::optional<int64_t> decode_cursor(const std::string& c) {
    if (c.empty()) return 0;
    if (c.size() > 32) return std::nullopt;
    auto b = base64url_decode(c);
    if (!b || b->size() < 2 || (*b)[0] != 'o') return std::nullopt;
    int64_t v = 0;
    for (size_t i = 1; i < b->size(); ++i) {
        uint8_t ch = (*b)[i];
        if (ch < '0' || ch > '9' || v > 100000000) return std::nullopt;
        v = v * 10 + (ch - '0');
    }
    return v;
}

std::string fts_query_from_text(const std::string& q) {
    std::string out;
    std::string tok;
    auto flush = [&] {
        if (tok.empty()) return;
        std::string esc;
        for (char c : tok) { if (c == '"') esc += "\"\""; else esc += c; }
        if (!out.empty()) out += ' ';
        out += "\"" + esc + "\"*";
        tok.clear();
    };
    int n = 0;
    for (unsigned char c : q) {
        if (c <= 0x20 || c == '"' || c == '*' || c == '(' || c == ')' || c == ':' || c == '^' || c == '+' || c == '-') {
            flush();
            if (++n > 16) break;   // at most 16 tokens
        } else tok += char(c);
    }
    flush();
    return out;
}

std::optional<TrackRow> Library::track(const std::string& id) {
    if (!valid_opaque_id(id)) return std::nullopt;
    std::lock_guard<std::mutex> g(mu_);
    std::string sql = std::string("SELECT ") + kTrackCols + " FROM tracks WHERE track_id=?1";
    Stmt s = db_.shared_read(sql.c_str());
    s.bind(1, id);
    if (!s.step()) return std::nullopt;
    return row_from(s);
}

std::optional<std::string> Library::root_path(const std::string& root_id) {
    std::lock_guard<std::mutex> g(mu_);
    Stmt s = db_.shared_read("SELECT canonical_path, status FROM library_roots WHERE root_id=?1");
    s.bind(1, root_id);
    if (!s.step()) return std::nullopt;
    if (s.text(1) != "online") return std::nullopt;
    return s.text(0);
}

std::optional<ArtworkRow> Library::artwork(const std::string& hash) {
    std::lock_guard<std::mutex> g(mu_);
    if (db_.restricted()) {
        auto allowed = db_.shared_read("SELECT 1 FROM tracks WHERE artwork_hash=?1 AND status NOT IN ('missing','corrupt') LIMIT 1");
        allowed.bind(1, hash);
        if (!allowed.step()) return std::nullopt;
    }
    Stmt s = db_.shared_read("SELECT artwork_hash, mime_type, cache_rel_path, width, height FROM artworks WHERE artwork_hash=?1");
    s.bind(1, hash);
    if (!s.step()) return std::nullopt;
    return ArtworkRow{s.text(0), s.text(1), s.text(2), int(s.i64(3)), int(s.i64(4))};
}

void Library::touch_artwork(const std::string& hash) {
    std::lock_guard<std::mutex> g(mu_);
    Stmt s = db_.prep("UPDATE artworks SET last_accessed_at=?2 WHERE artwork_hash=?1");
    s.bind(1, hash).bind(2, now_unix_sec());
    s.step();
}

json Library::track_json(const TrackRow& r) {
    std::lock_guard<std::mutex> g(mu_);
    std::string sql = std::string("SELECT ") + kTrackCols + " FROM tracks WHERE track_id=?1";
    Stmt s = db_.shared_read(sql.c_str());
    s.bind(1, r.track_id);
    if (!s.step()) return json::object();
    json j = item_from(s);
    j["credits"] = s.text(27); j["musicbrainz_id"] = s.text(28); j["isrc"] = s.text(29);
    return j;
}

std::optional<json> Library::browse(const std::string& section, const std::string& id, const std::string& cursor, int limit, std::string& code) {
    auto off = decode_cursor(cursor);
    if (!off) { code = "bad_request"; return std::nullopt; }
    if (limit < 1 || limit > 100) { code = "too_large"; return std::nullopt; }
    bool needs_id = (section == "album_tracks" || section == "artist_albums");
    if (needs_id && !valid_opaque_id(id)) { code = needs_id && id.empty() ? "bad_request" : "not_found"; return std::nullopt; }
    if (!needs_id && !id.empty()) { code = "bad_request"; return std::nullopt; }

    std::lock_guard<std::mutex> g(mu_);
    json items = json::array();
    const char* album_sql =
        "SELECT album_id, max(album), max(CASE WHEN album_artist<>'' THEN album_artist ELSE artist END), "
        "max(artwork_hash), max(year), count(*), max(artist_id), max(added_at) AS added "
        "FROM tracks WHERE status NOT IN ('corrupt','missing') %s GROUP BY album_id %s LIMIT ?1 OFFSET ?2";
    auto album_rows = [&](Stmt& s) {
        while (s.step()) {
            items.push_back({{"kind", "album"}, {"album_id", s.text(0)}, {"title", s.text(1)}, {"artist", s.text(2)},
                             {"artwork_hash", s.text(3)}, {"year", s.text(4)}, {"track_count", s.i64(5)},
                             {"artist_id", s.text(6)}});
        }
    };
    char buf[1024];
    if (section == "home" || section == "albums" || section == "artist_albums") {
        const char* where = section == "artist_albums" ? "AND artist_id=?3" : "";
        const char* order = section == "home" ? "ORDER BY added DESC" : "ORDER BY lower(max(album))";
        std::snprintf(buf, sizeof buf, album_sql, where, order);
        Stmt s = db_.shared_read(buf);
        s.bind(1, int64_t(limit) + 1).bind(2, *off);
        if (section == "artist_albums") s.bind(3, id);
        album_rows(s);
        if (section == "artist_albums" && items.empty() && *off == 0) { code = "not_found"; return std::nullopt; }
    } else if (section == "artists") {
        Stmt s = db_.shared_read(
            "SELECT artist_id, max(CASE WHEN album_artist<>'' THEN album_artist ELSE artist END) AS name, "
            "count(DISTINCT album_id), count(*) FROM tracks WHERE status NOT IN ('corrupt','missing') GROUP BY artist_id "
            "ORDER BY lower(name) LIMIT ?1 OFFSET ?2");
        s.bind(1, int64_t(limit) + 1).bind(2, *off);
        while (s.step())
            items.push_back({{"kind", "artist"}, {"artist_id", s.text(0)}, {"name", s.text(1)},
                             {"album_count", s.i64(2)}, {"track_count", s.i64(3)}});
    } else if (section == "recent" || section == "album_tracks") {
        std::string sql = std::string("SELECT ") + kTrackCols + " FROM tracks WHERE status NOT IN ('corrupt','missing') " +
            (section == "recent" ? "ORDER BY added_at DESC, rowid DESC" : "AND album_id=?3 ORDER BY disc_no, track_no, title") +
            " LIMIT ?1 OFFSET ?2";
        Stmt s = db_.shared_read(sql.c_str());
        s.bind(1, int64_t(limit) + 1).bind(2, *off);
        if (section == "album_tracks") s.bind(3, id);
        while (s.step()) { json j = item_from(s); j["kind"] = "track"; items.push_back(std::move(j)); }
        if (section == "album_tracks" && items.empty() && *off == 0) { code = "not_found"; return std::nullopt; }
    } else {
        code = "bad_request";
        return std::nullopt;
    }
    json out;
    if (int(items.size()) > limit) {
        items.erase(items.begin() + limit);
        out["next_cursor"] = encode_cursor(*off + limit);
    } else out["next_cursor"] = nullptr;
    out["items"] = std::move(items);
    out["section"] = section;
    return out;
}

std::optional<json> Library::search(const std::string& q, int limit, std::string& code) {
    if (q.empty() || q.size() > 128 || !utf8_valid(q)) { code = q.size() > 128 ? "too_large" : "bad_request"; return std::nullopt; }
    if (limit < 1 || limit > 50) { code = "too_large"; return std::nullopt; }
    auto nfc = utf8_nfc(q);
    std::string expr = fts_query_from_text(nfc ? *nfc : q);
    json out = {{"artists", json::array()}, {"albums", json::array()}, {"tracks", json::array()}};
    if (expr.empty()) return out;
    std::lock_guard<std::mutex> g(mu_);
    static const std::string cols = [] {
        std::string in = kTrackCols, o = "tracks.";
        for (char c : in) { o += c; if (c == ' ') o += "tracks."; }
        return o;
    }();
    std::string sql = "SELECT " + cols +
        " FROM tracks JOIN tracks_fts ON tracks_fts.rowid=tracks.rowid WHERE tracks_fts MATCH ?1 AND tracks.status NOT IN ('corrupt','missing') "
        "ORDER BY bm25(tracks_fts) LIMIT ?2";
    Stmt s = db_.shared_read(sql.c_str());
    s.bind(1, expr).bind(2, int64_t(limit) * 4);
    std::vector<std::string> seen_album, seen_artist;
    while (s.step()) {
        if (int(out["tracks"].size()) < limit) { json j = item_from(s); j["kind"] = "track"; out["tracks"].push_back(std::move(j)); }
        std::string al = s.text(25), ar = s.text(26);
        if (int(out["albums"].size()) < limit && std::find(seen_album.begin(), seen_album.end(), al) == seen_album.end()) {
            seen_album.push_back(al);
            out["albums"].push_back({{"kind", "album"}, {"album_id", al}, {"title", s.text(20)},
                                     {"artist", s.text(21).empty() ? s.text(19) : s.text(21)}, {"artwork_hash", s.text(6)}});
        }
        if (int(out["artists"].size()) < limit && std::find(seen_artist.begin(), seen_artist.end(), ar) == seen_artist.end()) {
            seen_artist.push_back(ar);
            out["artists"].push_back({{"kind", "artist"}, {"artist_id", ar}, {"name", s.text(21).empty() ? s.text(19) : s.text(21)}});
        }
    }
    if (!s.ok()) { code = "bad_request"; return std::nullopt; }
    return out;
}

std::optional<json> Library::playlist_list(const std::string& cursor, int limit, std::string& code) {
    auto off = decode_cursor(cursor);
    if (!off) { code = "bad_request"; return std::nullopt; }
    if (limit < 1 || limit > 100) { code = "too_large"; return std::nullopt; }
    std::lock_guard<std::mutex> g(mu_);
    Stmt s = db_.shared_read("SELECT p.playlist_id, p.name, p.updated_at, (SELECT count(*) FROM playlist_items i WHERE i.playlist_id=p.playlist_id) "
                      "FROM playlists p ORDER BY p.created_at, p.playlist_id LIMIT ?1 OFFSET ?2");
    s.bind(1, int64_t(limit) + 1).bind(2, *off);
    json items = json::array();
    while (s.step()) {
        json p = {{"playlist_id", s.text(0)}, {"name", s.text(1)}, {"updated_at", s.i64(2)}, {"track_count", s.i64(3)}, {"track_ids", json::array()}};
        Stmt t = db_.shared_read("SELECT track_id FROM playlist_items WHERE playlist_id=?1 ORDER BY position LIMIT 1000");
        t.bind(1, p["playlist_id"].get<std::string>());
        while (t.step()) p["track_ids"].push_back(t.text(0));
        if (!t.ok()) { code = "busy"; return std::nullopt; }   // a list read in part would look like one that has lost songs
        items.push_back(std::move(p));
    }
    if (!s.ok()) { code = "busy"; return std::nullopt; }
    json out;
    if (int(items.size()) > limit) { items.erase(items.begin() + limit); out["next_cursor"] = encode_cursor(*off + limit); }
    else out["next_cursor"] = nullptr;
    out["items"] = std::move(items);
    return out;
}

std::optional<std::string> Library::playlist_create(const std::string& name, std::string& code) {
    // [proposal] name: 1..64 code points of UTF-8, NFC, no control characters.
    auto nfc = utf8_nfc(name);
    if (!nfc || nfc->empty()) { code = "bad_request"; return std::nullopt; }
    if (utf8_codepoints(*nfc) > 64) { code = "too_large"; return std::nullopt; }
    for (unsigned char c : *nfc) if (c < 0x20 || c == 0x7F) { code = "bad_request"; return std::nullopt; }
    if (utf8_sanitize(*nfc, 256) != *nfc) { code = "bad_request"; return std::nullopt; }
    std::lock_guard<std::mutex> g(mu_);
    ++edits_;
    if (db_.in_doubt()) { code = "busy"; log::error("playlist_not_saved"); return std::nullopt; }   // see Db::in_doubt
    Stmt c = db_.prep("SELECT count(*) FROM playlists");
    if (!c.step()) { code = "busy"; return std::nullopt; }
    if (c.i64(0) >= 1000) { code = "too_large"; return std::nullopt; }
    auto rb = random_bytes(15);
    std::string id = base32_crockford(rb.data(), rb.size(), true);
    int64_t now = now_unix_sec();
    WaitForDisk disk(db_);
    Stmt s = db_.prep("INSERT INTO playlists(playlist_id, name, created_at, updated_at) VALUES(?1,?2,?3,?3)");
    s.bind(1, id).bind(2, *nfc).bind(3, now);
    s.step();
    if (!s.ok()) { code = "busy"; return std::nullopt; }
    return id;
}

bool Library::playlist_mutate(const std::string& pid, const std::string& op, const std::string& track_id, int64_t pos, std::string& code) {
    if (!valid_opaque_id(pid)) { code = "not_found"; return false; }
    std::lock_guard<std::mutex> g(mu_);
    ++edits_;
    if (db_.in_doubt()) { code = "busy"; log::error("playlist_not_saved"); return false; }   // see Db::in_doubt
    Stmt e = db_.prep("SELECT 1 FROM playlists WHERE playlist_id=?1");
    e.bind(1, pid);
    if (!e.step()) { code = e.ok() ? "not_found" : "busy"; return false; }
    std::vector<std::string> items;
    std::vector<std::pair<size_t, std::string>> hidden;
    {   // The list is written again from this: a read that stopped half way must not get there.
        Stmt t = db_.shared_read(db_.restricted() ?
            "SELECT i.track_id, EXISTS(SELECT 1 FROM tracks t WHERE t.track_id=i.track_id) "
            "FROM main.playlist_items i WHERE i.playlist_id=?1 ORDER BY i.position" :
            "SELECT track_id,1 FROM playlist_items WHERE playlist_id=?1 ORDER BY position");
        t.bind(1, pid);
        while (t.step()) {
            if (t.i64(1)) items.push_back(t.text(0));
            else hidden.emplace_back(items.size() + hidden.size(), t.text(0));
        }
        if (!t.ok()) { code = "busy"; return false; }
    }
    const int64_t count = int64_t(items.size());
    if (op == "add") {
        if (!valid_opaque_id(track_id)) { code = "not_found"; return false; }
        Stmt t = db_.shared_read("SELECT 1 FROM tracks WHERE track_id=?1"); t.bind(1, track_id);
        if (!t.step()) { code = t.ok() ? "not_found" : "busy"; return false; }
        if (items.size() + hidden.size() >= 10000) { code = "too_large"; return false; }
        if (pos < 0 || pos > count) pos = count;
        items.insert(items.begin() + pos, track_id);
    } else if (op == "remove") {
        if (pos < 0 || pos >= count) { code = "not_found"; return false; }
        if (!track_id.empty() && items[size_t(pos)] != track_id) { code = "not_found"; return false; }
        items.erase(items.begin() + pos);
    } else if (op == "move") {
        // move the item currently holding track_id to pos
        auto it = std::find(items.begin(), items.end(), track_id);
        if (it == items.end()) { code = "not_found"; return false; }
        if (pos < 0 || pos >= count) { code = "too_large"; return false; }
        std::string t = *it; items.erase(it); items.insert(items.begin() + pos, t);
    } else { code = "bad_request"; return false; }
    // Operations address visible positions. Preserve hidden entries even on a mixed playlist.
    if (!hidden.empty()) {
        std::vector<std::string> full;
        full.reserve(items.size() + hidden.size());
        auto t = items.begin();
        for (auto& [position, id] : hidden) {
            while (t != items.end() && full.size() < position) full.push_back(std::move(*t++));
            full.push_back(std::move(id));
        }
        while (t != items.end()) full.push_back(std::move(*t++));
        items.swap(full);
    }
    WaitForDisk disk(db_);
    if (!db_.begin()) { code = "busy"; return false; }
    bool ok = true;
    {
        Stmt d = db_.prep("DELETE FROM playlist_items WHERE playlist_id=?1"); d.bind(1, pid); d.step();
        ok = d.ok();
        Stmt ins = db_.prep("INSERT INTO playlist_items(playlist_id, position, track_id) VALUES(?1,?2,?3)");
        for (size_t i = 0; ok && i < items.size(); ++i) { ins.reset(); ins.bind(1, pid).bind(2, int64_t(i)).bind(3, items[i]); ins.step(); ok = ins.ok(); }
        Stmt u = db_.prep("UPDATE playlists SET updated_at=?2 WHERE playlist_id=?1"); u.bind(1, pid).bind(2, now_unix_sec());
        if (ok) { u.step(); ok = u.ok(); }
    }
    // All of it or nothing, and "ok" only when it is on the disk file: the person is told otherwise (busy, PROTOCOL.md 2.3).
    if (!ok) db_.rollback();
    if (!ok || !db_.commit()) { code = "busy"; log::error("playlist_not_saved"); return false; }
    return true;
}

int64_t Library::track_count() {
    std::lock_guard<std::mutex> g(mu_);
    Stmt s = db_.shared_read("SELECT count(*) FROM tracks WHERE status<>'missing'");
    return s.step() ? s.i64(0) : 0;
}

json Library::health_summary() {
    std::lock_guard<std::mutex> g(mu_);
    json j;
    Stmt r = db_.shared_read("SELECT status, count(*) FROM library_roots GROUP BY status");
    // A root that is there but cannot be read is "unreadable" (C-02 review N5): its own count. roots_offline
    // keeps its v1 meaning for core.health (every root that is not online, unreadable ones included);
    // roots_unreadable (v1.1, additive) says how many of those are unreadable (core-wire review L1).
    int64_t on = 0, offl = 0, unread = 0;
    while (r.step()) {
        std::string st = r.text(0);
        if (st == "online") on = r.i64(1);
        else if (st == "unreadable") unread += r.i64(1);
        else offl += r.i64(1);
    }
    j["roots_online"] = on; j["roots_offline"] = offl + unread; j["roots_unreadable"] = unread;
    Stmt t = db_.shared_read("SELECT status, count(*) FROM tracks WHERE status<>'missing' GROUP BY status");
    json tc = {{"online", 0}, {"offline", 0}, {"corrupt", 0}};
    while (t.step()) tc[t.text(0)] = t.i64(1);
    j["tracks"] = tc;
    return j;
}

} // namespace fidenne
