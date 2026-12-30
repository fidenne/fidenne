// SPDX-License-Identifier: GPL-3.0-only
#include "db.hpp"
#include "../common/log.hpp"
#include "../common/util.hpp"

#include <sqlite3.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include "platform/files.hpp"
#include "platform/fspath.hpp"
#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

namespace fidenne {

namespace {
thread_local int64_t t_errors = 0;
void count_error(DbState* st, int rc) {
    ++t_errors;
    if (int c = rc & 0xff; st && (c == SQLITE_CORRUPT || c == SQLITE_NOTADB)) { ++st->corrupt; int none = 0; st->doubt.compare_exchange_strong(none, 1); }
}
} // namespace

Stmt& Stmt::operator=(Stmt&& o) noexcept {
    if (this != &o) { if (s_) sqlite3_finalize(s_); db_ = o.db_; s_ = o.s_; st_ = o.st_; ok_ = o.ok_; o.s_ = nullptr; }
    return *this;
}
Stmt::~Stmt() { if (s_) sqlite3_finalize(s_); }
Stmt& Stmt::bind(int i, int64_t v) { if (s_) sqlite3_bind_int64(s_, i, v); return *this; }
Stmt& Stmt::bind(int i, std::string_view t) { if (s_) sqlite3_bind_text(s_, i, t.data(), int(t.size()), SQLITE_TRANSIENT); return *this; }
Stmt& Stmt::bind_blob(int i, const void* p, size_t n) { if (s_) sqlite3_bind_blob(s_, i, n ? p : "", int(n), SQLITE_TRANSIENT); return *this; }
Stmt& Stmt::bind_null(int i) { if (s_) sqlite3_bind_null(s_, i); return *this; }
bool Stmt::step() {
    if (!s_) { ok_ = false; return false; }
    if (st_ && st_->in_tx && sqlite3_get_autocommit(db_) && !sqlite3_stmt_readonly(s_)) { ok_ = false; ++t_errors; return false; }
    int rc = sqlite3_step(s_);
    if (rc == SQLITE_ROW) return true;
    ok_ = (rc == SQLITE_DONE);
    if (!ok_) log::warn("db_step_failed", {{"rc", int64_t(rc)}});
    if (!ok_ && (rc & 0xff) != SQLITE_CONSTRAINT) count_error(st_, rc);
    return false;
}
void Stmt::reset() { if (s_) { sqlite3_reset(s_); sqlite3_clear_bindings(s_); } ok_ = true; }
int64_t Stmt::i64(int c) const { return sqlite3_column_int64(s_, c); }
std::string Stmt::text(int c) const {
    const unsigned char* t = sqlite3_column_text(s_, c);
    return t ? std::string(reinterpret_cast<const char*>(t), size_t(sqlite3_column_bytes(s_, c))) : std::string();
}
std::string Stmt::blob(int c) const {
    const void* b = sqlite3_column_blob(s_, c);
    return b ? std::string(static_cast<const char*>(b), size_t(sqlite3_column_bytes(s_, c))) : std::string();
}
bool Stmt::is_null(int c) const { return sqlite3_column_type(s_, c) == SQLITE_NULL; }

Db::~Db() { close(); }
bool Db::open(const std::string& path, bool create) {
    close();
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | (create ? SQLITE_OPEN_CREATE : 0);
    rc_ = sqlite3_open_v2(path.c_str(), &h_, flags, nullptr);
    if (rc_ != SQLITE_OK) { close(); return false; }
    sqlite3_busy_timeout(h_, 5000);
    sqlite3_extended_result_codes(h_, 1);
    return true;
}
bool Db::open_backup(const std::string& path) {
    close();
    std::string uri = "file:";
    for (unsigned char c : path) {
        char hex[4];
        if (c == '%' || c == '?' || c == '#') { std::snprintf(hex, sizeof hex, "%%%02x", c); uri += hex; } else uri += char(c);
    }
    rc_ = sqlite3_open_v2((uri + "?immutable=1").c_str(), &h_, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc_ != SQLITE_OK) { close(); return false; }
    return true;
}
void Db::keep_wal(bool on) { if (h_) sqlite3_db_config(h_, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, int(on), nullptr); }
void Db::close() { managed_ = restricted_ = false; if (h_) { sqlite3_close_v2(h_); h_ = nullptr; } st_.in_tx = false; }
bool Db::begin() {
    if (!exec("BEGIN IMMEDIATE")) { rollback(); return false; }   // it can fail and be open all the same: everything after it would wait in it
    st_.in_tx = true;
    return true;
}
bool Db::commit() {
    bool open = h_ && !sqlite3_get_autocommit(h_), ok = open && exec("COMMIT");
    if (!open) ++t_errors;   // SQLite has taken it back already
    if (!ok) rollback();
    st_.in_tx = false;
    return ok;
}
int64_t Db::errors() { return t_errors; }
void Db::wait_for_disk(bool on) { exec(on ? "PRAGMA synchronous=FULL" : "PRAGMA synchronous=NORMAL"); }
DbCheck Db::look(const std::string& path, const std::atomic<bool>* stop) {
    return look(path, stop ? std::function<bool()>([stop] { return stop->load(); }) : std::function<bool()>());
}
DbCheck Db::look(const std::string& path, std::function<bool()> stop) {
    const int64_t before = st_.corrupt;
    Db file;
    if (!file.open(path, false)) return DbCheck::Failed;
    if (stop) sqlite3_progress_handler(file.h_, 10000, [](void* s) { return int((*static_cast<std::function<bool()>*>(s))()); }, &stop);
    DbCheck c = file.check();
    if (c == DbCheck::Damaged && st_.doubt.exchange(2) != 2) log::error("library_db_damaged", {{"rc", int64_t(file.rc())}});
    if (c == DbCheck::Ok && st_.corrupt == before) st_.doubt = 0;
    return c;
}
void Db::rollback() {
    if (h_ && !sqlite3_get_autocommit(h_)) exec("ROLLBACK");
    st_.in_tx = false;
}
bool Db::exec(const char* sql) {
    if (!h_) return false;
    char* err = nullptr;
    int rc = sqlite3_exec(h_, sql, nullptr, nullptr, &err);
    if (err) sqlite3_free(err);
    if (rc != SQLITE_OK) { log::warn("db_exec_failed", {{"rc", int64_t(rc)}}); count_error(&st_, rc); }
    return rc == SQLITE_OK;
}
bool Db::restrict_roots(const std::vector<std::pair<std::string, std::string>>& roots, bool managed) {
    restricted_ = true;
    managed_ = managed;
    if (!exec("CREATE TEMP TABLE shared_roots(root_id TEXT PRIMARY KEY, path TEXT NOT NULL)")) return false;
    auto add = prep("INSERT OR IGNORE INTO temp.shared_roots VALUES(?1,?2)");
    if (!add) return false;
    for (const auto& [id, path] : roots) {
        add.reset();
        add.bind(1, id).bind(2, path);
        add.step();
        if (!add.ok()) return false;
    }
    return true;
}

bool Db::admit_root(const std::string& id, const std::string& path) {
    if (!restricted_) return true;
    if (!managed_) return false;
    auto add = prep("INSERT OR IGNORE INTO temp.shared_roots VALUES(?1,?2)");
    if (!add) return false;
    add.bind(1, id).bind(2, path);
    add.step();
    return add.ok();
}

Stmt Db::shared_read(const char* sql) {
    if (!restricted_) return prep(sql);
    // Only this SELECT sees the filtered tables. Preserve the original rowid for FTS,
    // the stored playlist positions and every index row for a later re-share.
    static const std::string prefix =
        "WITH library_roots AS (SELECT r.* FROM main.library_roots r JOIN temp.shared_roots s "
        "ON r.root_id=s.root_id AND r.canonical_path=s.path), "
        "tracks AS (SELECT t.* FROM main.tracks t "
        "WHERE t.root_id IN (SELECT root_id FROM library_roots)";
    // Explicit folder removal deletes its root and leaves missing tracks addressable
    // (PROTOCOL 2.5). An env-only share still has a root row and must stay hidden.
    static const std::string removed =
        " OR (t.status='missing' AND NOT EXISTS "
        "(SELECT 1 FROM main.library_roots r WHERE r.root_id=t.root_id))";
    static const std::string suffix =
        "), playlist_items AS (SELECT i.* FROM main.playlist_items i WHERE EXISTS "
        "(SELECT 1 FROM tracks t WHERE t.track_id=i.track_id)) ";
    static const std::string fixed = prefix + suffix, managed = prefix + removed + suffix;
    return prep(((managed_ ? managed : fixed) + sql).c_str());
}

Stmt Db::prep(const char* sql) {
    sqlite3_stmt* s = nullptr;
    if (!h_ || sqlite3_prepare_v2(h_, sql, -1, &s, nullptr) != SQLITE_OK) {
        log::error("db_prepare_failed", {{"rc", int64_t(h_ ? sqlite3_errcode(h_) : -1)}});
        count_error(&st_, h_ ? sqlite3_errcode(h_) : SQLITE_CANTOPEN);
        return Stmt();
    }
    return Stmt(h_, s, &st_);
}
int64_t Db::last_rowid() const { return sqlite3_last_insert_rowid(h_); }
int Db::changes() const { return sqlite3_changes(h_); }
std::string Db::errmsg() const { return h_ ? sqlite3_errmsg(h_) : "closed"; }
DbCheck Db::check() {
    if (!h_) { rc_ = SQLITE_CANTOPEN; return DbCheck::Failed; }
    sqlite3_stmt* s = nullptr;
    rc_ = sqlite3_prepare_v2(h_, "PRAGMA quick_check(1)", -1, &s, nullptr);
    if (rc_ == SQLITE_OK) rc_ = sqlite3_step(s);
    if (rc_ == SQLITE_ROW) {
        const unsigned char* t = sqlite3_column_text(s, 0);
        rc_ = t && std::string_view(reinterpret_cast<const char*>(t)) == "ok" ? SQLITE_OK : SQLITE_CORRUPT;
    }
    sqlite3_finalize(s);
    if (rc_ == SQLITE_OK) return DbCheck::Ok;
    int c = rc_ & 0xff;
    return c == SQLITE_CORRUPT || c == SQLITE_NOTADB ? DbCheck::Damaged : DbCheck::Failed;
}
bool Db::backup_to(const std::string& path) {
    sqlite3* dst = nullptr;
    std::string tmp = path + ".tmp";
    fileops::unlink(tmp.c_str());
    if (sqlite3_open_v2(tmp.c_str(), &dst, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) { sqlite3_close(dst); return false; }
    sqlite3_backup* b = sqlite3_backup_init(dst, "main", h_, "main");
    bool ok = false;
    if (b) { ok = sqlite3_backup_step(b, -1) == SQLITE_DONE; sqlite3_backup_finish(b); }
    sqlite3_close(dst);
    if (ok) { fileops::chmod(tmp.c_str(), 0600); ok = fileops::rename(tmp.c_str(), path.c_str()) == 0; }
    else fileops::unlink(tmp.c_str());
    return ok;
}

void configure_connection(Db& db) {
    db.exec("PRAGMA journal_mode=WAL");
    db.exec("PRAGMA synchronous=NORMAL");
    db.exec("PRAGMA foreign_keys=ON");
    db.exec("PRAGMA wal_autocheckpoint=1000");
    db.exec("PRAGMA temp_store=MEMORY");
}

namespace {

const char* kSchemaV1 = R"SQL(
CREATE TABLE IF NOT EXISTS schema_meta (k TEXT PRIMARY KEY, v TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS library_roots (
  root_id TEXT PRIMARY KEY,
  canonical_path TEXT NOT NULL,
  status TEXT NOT NULL DEFAULT 'offline',
  last_seen_at INTEGER NOT NULL DEFAULT 0,
  last_scan_at INTEGER NOT NULL DEFAULT 0,
  scan_gen INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS tracks (
  rowid INTEGER PRIMARY KEY,
  track_id TEXT NOT NULL UNIQUE,
  root_id TEXT NOT NULL,
  rel_path BLOB NOT NULL,
  file_size INTEGER NOT NULL,
  mtime_ns INTEGER NOT NULL,
  status TEXT NOT NULL,
  corrupt_fail_count INTEGER NOT NULL DEFAULT 0,
  title TEXT NOT NULL DEFAULT '', artist TEXT NOT NULL DEFAULT '', album TEXT NOT NULL DEFAULT '',
  album_artist TEXT NOT NULL DEFAULT '', disc_no INTEGER NOT NULL DEFAULT 0, track_no INTEGER NOT NULL DEFAULT 0,
  year TEXT NOT NULL DEFAULT '',
  duration_ms INTEGER NOT NULL DEFAULT 0,
  codec TEXT NOT NULL DEFAULT '', sample_rate_hz INTEGER NOT NULL DEFAULT 0, bit_depth INTEGER NOT NULL DEFAULT 0,
  channels INTEGER NOT NULL DEFAULT 0, is_lossless INTEGER NOT NULL DEFAULT 0, is_dsd INTEGER NOT NULL DEFAULT 0,
  is_float INTEGER NOT NULL DEFAULT 0,
  audio_offset INTEGER NOT NULL DEFAULT 0, audio_bytes INTEGER NOT NULL DEFAULT 0, block_align INTEGER NOT NULL DEFAULT 0,
  seek_hint TEXT NOT NULL DEFAULT '',
  artwork_hash TEXT NOT NULL DEFAULT '',
  credits TEXT NOT NULL DEFAULT '', musicbrainz_id TEXT NOT NULL DEFAULT '', isrc TEXT NOT NULL DEFAULT '',
  album_id TEXT NOT NULL DEFAULT '', artist_id TEXT NOT NULL DEFAULT '',
  album_key TEXT NOT NULL DEFAULT '', artist_key TEXT NOT NULL DEFAULT '',
  scan_gen INTEGER NOT NULL DEFAULT 0,
  added_at INTEGER NOT NULL DEFAULT 0,
  change_seq INTEGER NOT NULL DEFAULT 0,
  updated_at INTEGER NOT NULL DEFAULT 0,
  UNIQUE(root_id, rel_path)
);
CREATE INDEX IF NOT EXISTS tracks_album ON tracks(album_id, disc_no, track_no);
CREATE INDEX IF NOT EXISTS tracks_artist ON tracks(artist_id);
CREATE INDEX IF NOT EXISTS tracks_added ON tracks(added_at DESC);
CREATE INDEX IF NOT EXISTS tracks_root ON tracks(root_id, scan_gen);
CREATE VIRTUAL TABLE IF NOT EXISTS tracks_fts USING fts5(
  title, artist, album, album_artist, content='tracks', content_rowid='rowid',
  tokenize='unicode61 remove_diacritics 2');
CREATE TRIGGER IF NOT EXISTS tracks_ai AFTER INSERT ON tracks BEGIN
  INSERT INTO tracks_fts(rowid, title, artist, album, album_artist) VALUES (new.rowid, new.title, new.artist, new.album, new.album_artist);
END;
CREATE TRIGGER IF NOT EXISTS tracks_ad AFTER DELETE ON tracks BEGIN
  INSERT INTO tracks_fts(tracks_fts, rowid, title, artist, album, album_artist) VALUES ('delete', old.rowid, old.title, old.artist, old.album, old.album_artist);
END;
CREATE TRIGGER IF NOT EXISTS tracks_au AFTER UPDATE OF title, artist, album, album_artist ON tracks BEGIN
  INSERT INTO tracks_fts(tracks_fts, rowid, title, artist, album, album_artist) VALUES ('delete', old.rowid, old.title, old.artist, old.album, old.album_artist);
  INSERT INTO tracks_fts(rowid, title, artist, album, album_artist) VALUES (new.rowid, new.title, new.artist, new.album, new.album_artist);
END;
CREATE TABLE IF NOT EXISTS artworks (
  artwork_hash TEXT PRIMARY KEY,
  mime_type TEXT NOT NULL,
  width INTEGER NOT NULL DEFAULT 0, height INTEGER NOT NULL DEFAULT 0,
  cache_rel_path TEXT NOT NULL DEFAULT '',
  size_bytes INTEGER NOT NULL DEFAULT 0,
  last_accessed_at INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS playlists (
  playlist_id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS playlist_items (
  playlist_id TEXT NOT NULL REFERENCES playlists(playlist_id) ON DELETE CASCADE,
  position INTEGER NOT NULL,
  track_id TEXT NOT NULL,
  PRIMARY KEY (playlist_id, position)
);
)SQL";

// content_fp: '' = not looked at yet, '-' = the audio gives none (silence, unknown container), else the fingerprint
// (probe.cpp). status 'missing' (new): the file is gone, the row keeps its id and tags. A missing row whose path is used
// by another song has a rel_path that no file can have: a zero byte and its track_id.
const char* kMigrate1to2 = R"SQL(
ALTER TABLE tracks ADD COLUMN content_fp TEXT NOT NULL DEFAULT '';
ALTER TABLE tracks ADD COLUMN missing_since INTEGER NOT NULL DEFAULT 0;
CREATE INDEX tracks_fp ON tracks(content_fp, status) WHERE length(content_fp) > 1;
CREATE INDEX tracks_nofp ON tracks(file_size) WHERE length(content_fp) < 2;
CREATE INDEX playlist_items_track ON playlist_items(track_id);
)SQL";

// schema_meta 'fp_version': the kind of the values in content_fp. Another kind (unreleased builds wrote "fp1") never equals a
// new one, so it is taken out and the next scan reads it again. No new schema: an older Core only does the same work again.
bool renew_fingerprints(Db& db) {
    const char* kVersion = "2";
    {
        Stmt s = db.prep("SELECT v FROM schema_meta WHERE k='fp_version'");
        bool there = s.step();
        if (!s.ok()) return false;
        if (there && s.text(0) == kVersion) return true;
    }
    if (!db.begin()) return false;
    bool ok = db.exec("UPDATE tracks SET content_fp='' WHERE content_fp<>''");
    if (ok) {
        Stmt s = db.prep("INSERT INTO schema_meta(k,v) VALUES('fp_version',?1) ON CONFLICT(k) DO UPDATE SET v=excluded.v");
        s.bind(1, kVersion);
        s.step();
        ok = s.ok();
    }
    if (!ok) { db.rollback(); return false; }
    return db.commit();
}

// 0: no table at all, so a file whose creation did not get far. -1: something else, or it cannot be read.
int schema_version(Db& db) {
    Stmt t = db.prep("SELECT count(*), count(CASE WHEN name='schema_meta' THEN 1 END) FROM sqlite_master WHERE type='table'");
    if (!t || !t.step()) return -1;
    if (t.i64(0) == 0) return 0;
    if (t.i64(1) == 0) return -1;
    Stmt s = db.prep("SELECT v FROM schema_meta WHERE k='schema_version'");
    if (!s || !s.step()) return -1;
    int v = std::atoi(s.text(0).c_str());
    return v > 0 ? v : -1;
}

int64_t count_rows(Db& db, const char* table) {
    Stmt s = db.prep((std::string("SELECT count(*) FROM ") + table).c_str());
    return s && s.step() ? s.i64(0) : -1;
}

bool apply_schema(Db& db, int from, const std::string& kept) {
    if (!db.begin()) return false;
    bool ok = true;
    if (from < 1) ok = db.exec(kSchemaV1);
    if (from < 2) ok = ok && db.exec(kMigrate1to2);
    if (ok) {
        Stmt s = db.prep("INSERT INTO schema_meta(k,v) VALUES('schema_version',?1),('updated_at',?2) "
                         "ON CONFLICT(k) DO UPDATE SET v=excluded.v");
        s.bind(1, std::to_string(kLibrarySchemaVersion)).bind(2, std::to_string(now_unix_sec()));
        s.step();
        ok = s.ok();
        if (ok && !kept.empty()) {
            Stmt k = db.prep("INSERT INTO schema_meta(k,v) VALUES('kept_backups',?1)");
            k.bind(1, kept);
            k.step();
            ok = k.ok();
        }
    }
    if (!ok) { db.rollback(); return false; }
    return db.commit();
}

std::vector<std::string> list_backups(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = ::opendir(dir.c_str());
    if (!d) return out;
    while (dirent* e = ::readdir(d)) {
        std::string n = e->d_name;
        if (n.rfind("library-", 0) == 0 && n.size() > 11 && n.compare(n.size() - 3, 3, ".db") == 0) out.push_back(dir + "/" + n);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());  // names carry a sortable timestamp
    return out;
}

std::string name_of(const std::string& p) { return p.substr(p.rfind('/') + 1); }

// The names in schema_meta 'kept_backups' (LibraryOpenReport). false: they could not be read.
bool kept_backups(Db& db, std::vector<std::string>& out) {
    out.clear();
    Stmt s = db.prep("SELECT v FROM schema_meta WHERE k='kept_backups'");
    if (!s.step()) return s.ok();
    std::string v = s.text(0);
    for (size_t a = 0, b; a < v.size(); a = b + 1) { b = std::min(v.find(',', a), v.size()); if (b > a) out.push_back(v.substr(a, b - a)); }
    return true;
}

bool copy_file(const std::string& from, const std::string& to) {
    FILE* a = fileops::fopen(from.c_str(), "rb");
    if (!a) return false;
    std::string tmp = to + ".tmp";
    FILE* b = fileops::fopen(tmp.c_str(), "wb");
    if (!b) { std::fclose(a); return false; }
    char buf[65536];
    size_t n; bool ok = true;
    while ((n = std::fread(buf, 1, sizeof buf, a)) > 0) if (std::fwrite(buf, 1, n, b) != n) { ok = false; break; }
    ok = !std::ferror(a) && ok;
    std::fclose(a);
    fileops::private_file(b, tmp);
    ok = std::fflush(b) == 0 && ok;
    ok = ok && fileops::sync_file(b);
    ok = std::fclose(b) == 0 && ok;
    ok = ok && fileops::rename(tmp.c_str(), to.c_str()) == 0;
    if (!ok) fileops::unlink(tmp.c_str());
    return ok;
}

bool file_exists(const std::string& p) { fileops::FileStat st{}; return fileops::lstat(p.c_str(), &st) == 0; }

std::string dir_of(const std::string& p) {
    size_t i = p.rfind('/');
    return i == std::string::npos ? "." : i == 0 ? "/" : p.substr(0, i);
}

// quick_check also calls a page damaged that the disk did not deliver. So: can the file be read to its end?
bool readable(const std::string& path) {
    int fd = fileops::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT;
    char buf[65536];
    ssize_t n;
    while ((n = fileops::read(fd, buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR)) {}
    fileops::close(fd);
    return n == 0;
}

const char* reason_of(int rc, const std::string& path) {
    struct statvfs s{};
    bool full = (rc & 0xff) == SQLITE_FULL || (fileops::statvfs(dir_of(path).c_str(), &s) == 0 && uint64_t(s.f_bavail) * s.f_frsize < 1024 * 1024);
    switch (rc & 0xff) {
        case SQLITE_BUSY: case SQLITE_LOCKED: case SQLITE_PROTOCOL: return "in_use";
        case SQLITE_PERM: case SQLITE_READONLY: case SQLITE_AUTH: return "no_access";
        case SQLITE_CANTOPEN: return full ? "disk_full" : "no_access";
        default: return full ? "disk_full" : "read_error";
    }
}

// The newest good backup; one with playlists before any without. "" = there is none. false: one of them could not be
// looked at (permission, disk), so nobody knows.
bool best_backup(const std::string& backup_dir, std::string& out, int& rc) {
    out.clear();
    if (fileops::access(backup_dir.c_str(), R_OK | X_OK) != 0) { rc = SQLITE_CANTOPEN; return errno == ENOENT; }
    auto all = list_backups(backup_dir);
    for (auto it = all.rbegin(); it != all.rend(); ++it) {
        Db b;
        DbCheck c = b.open_backup(*it) ? b.check() : DbCheck::Failed;
        if (c == DbCheck::Damaged && !readable(*it)) { rc = SQLITE_IOERR; return false; }
        if (c == DbCheck::Failed) { rc = b.rc(); return false; }
        if (c == DbCheck::Damaged) continue;
        int v = schema_version(b);
        if (v < 1 || v > kLibrarySchemaVersion) continue;
        if (count_rows(b, "playlists") > 0) { out = *it; return true; }
        if (out.empty()) out = *it;
    }
    return true;
}

// Moves library.db, -wal and -shm out of the way under a name that none of them has yet.
bool put_aside(const std::string& path) {
    auto taken = [](const std::string& p) { return file_exists(p) || file_exists(p + "-wal") || file_exists(p + "-shm"); };
    if (!taken(path)) return true;
    std::string to;
    auto old = library_put_aside(path);
    // A stop right after the first of the three moves: the -wal belongs to the file that went before it.
    if (!file_exists(path) && !old.empty()) to = dir_of(path) + "/" + old.back();
    if (to.empty() || file_exists(to + "-wal") || file_exists(to + "-shm")) {
        char t[32];
        time_t now = ::time(nullptr);
        struct tm u{};
        fileops::utc_tm(now, &u);
        std::strftime(t, sizeof t, ".broken-%Y%m%d-%H%M%S", &u);
        to = path + t;
        for (int i = 2; taken(to); ++i) to = path + t + "-" + std::to_string(i);
    }
    for (const char* s : {"", "-wal", "-shm"})
        if (file_exists(path + s) && fileops::rename((path + s).c_str(), (to + s).c_str()) != 0) return false;
    fileops::sync_dir(dir_of(path));
    log::warn("library_db_put_aside", {{"name", log::word(to.substr(to.rfind('/') + 1))}});
    return true;
}

} // namespace

std::vector<std::string> library_put_aside(const std::string& path) {
    std::vector<std::string> out;
    const std::string start = path.substr(path.rfind('/') + 1) + ".broken";
    auto ends = [](const std::string& n, const char* s) { return n.size() > 4 && n.compare(n.size() - 4, 4, s) == 0; };
    if (DIR* d = ::opendir(dir_of(path).c_str())) {
        while (dirent* e = ::readdir(d)) {
            std::string n = e->d_name;
            if (n.rfind(start, 0) == 0 && !ends(n, "-wal") && !ends(n, "-shm")) out.push_back(n);
        }
        ::closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool emptied_with_wal(const std::string& path) {
    fileops::FileStat m{}, w{};
    return fileops::stat(path.c_str(), &m) == 0 && m.st_size == 0 && fileops::stat((path + "-wal").c_str(), &w) == 0 && w.st_size > 0;
}

bool may_write_db(const std::string& path) {
    for (const char* s : {"", "-wal", "-shm"})
        if (!fileops::writable_if_present(path + s)) return false;
    return true;
}

void rotate_backups(const std::vector<std::string>& files, const char* table, size_t keep) {
    size_t with = 0, without = 0;
    for (auto it = files.rbegin(); it != files.rend(); ++it) {
        Db b;
        int64_t n = b.open_backup(*it) ? count_rows(b, table) : -1;
        b.close();
        if (n < 0) continue;
        if (++(n > 0 ? with : without) > keep) fileops::unlink(it->c_str());
    }
}

bool backup_library_db(Db& db, const std::string& backup_dir, const char* reason, std::string* made) {
    mkdirs(backup_dir, 0700);
    char name[64];
    std::snprintf(name, sizeof name, "library-%013lld.db", static_cast<long long>(now_unix_ms()));
    if (DIR* d = ::opendir(backup_dir.c_str())) {   // what a stop in the middle of an earlier backup has left
        while (dirent* e = ::readdir(d)) {
            std::string n = e->d_name;
            if (n.rfind("library-", 0) == 0 && n.find(".db.tmp") != std::string::npos) fileops::unlink((backup_dir + "/" + n).c_str());
        }
        ::closedir(d);
    }
    const std::string to = backup_dir + "/" + name;
    bool ok = db.backup_to(to);
    if (ok) {
        Db b;
        DbCheck c = b.open_backup(to) ? b.check() : DbCheck::Failed;
        ok = c == DbCheck::Ok;
        if (c == DbCheck::Damaged) db.suspect();   // the copy or the library itself: look() tells
        if (!ok) { log::error("library_db_copy_not_good", {{"rc", int64_t(b.rc())}}); b.close(); fileops::unlink(to.c_str()); }
    }
    log::info(ok ? "db_backup_ok" : "db_backup_failed", {{"reason", std::string(reason)}});
    std::vector<std::string> kept;
    if (ok && kept_backups(db, kept)) {
        auto files = list_backups(backup_dir);
        files.erase(std::remove_if(files.begin(), files.end(), [&](const std::string& f) { return std::find(kept.begin(), kept.end(), name_of(f)) != kept.end(); }), files.end());
        rotate_backups(files, "playlists", 3);
    }
    if (ok && made) *made = to;
    return ok;
}

bool Db::open_existing_checked(const std::string& path, int version, const std::function<bool()>& validate,
                               const platform::InstanceLock* read_pin) {
    if (h_ || !validate) return false;
    auto valid_rows = [&] {
        if (!quick_check()) return false;
        auto meta = prep("SELECT v FROM schema_meta WHERE k='schema_version'");
        if (!meta.step() || meta.text(0) != std::to_string(version) || meta.step() || !meta.ok()) return false;
        auto fk = prep("PRAGMA foreign_key_check");
        return fk && !fk.step() && fk.ok() && validate();
    };
    if (read_pin) {
#ifdef _WIN32
        if (!read_pin->holds_clean_database(path) || !open_backup(path)) return false;
        if (sqlite3_db_readonly(h_, "main") == 1 &&
            exec("PRAGMA temp_store=MEMORY; PRAGMA query_only=ON") &&
            valid_rows() && read_pin->holds_clean_database(path)) return true;
        close();
#endif
        return false;
    }
    // The managed profile never adopts a pending restore or recovers a rollback journal.
    fileops::FileStat st{};
    if (path.empty() || path.find('\0') != std::string::npos || path == ":memory:" ||
        path.rfind("file:", 0) == 0 || fileops::stat(path.c_str(), &st) != 0 || st.st_size == 0 ||
        file_exists(path + ".restore") ||
        file_exists(path + "-journal") || !may_write_db(path) || !open(path, false)) return false;

    auto check_existing = [&] {
        if (sqlite3_db_readonly(h_, "main") != 0 ||
            sqlite3_db_config(h_, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) != SQLITE_OK ||
            !exec("PRAGMA synchronous=NORMAL; PRAGMA foreign_keys=ON; PRAGMA temp_store=MEMORY")) return false;
        {
            auto mode = prep("PRAGMA journal_mode");
            if (!mode.step() || mode.text(0) != "wal") return false;
        }
        return begin() && exec("PRAGMA query_only=ON") && valid_rows();
    };
    if (!check_existing() || !commit() || !exec("PRAGMA query_only=OFF")) {
        rollback();
        close();
        return false;
    }
    // No checkpoint on close, even if a later managed startup check rejects the profile.
    return true;
}

bool open_existing_library_db(Db& db, const std::string& path, const platform::InstanceLock* read_pin) {
    return db.open_existing_checked(path, kLibrarySchemaVersion, [&] {
        auto meta = db.prep("SELECT v FROM schema_meta WHERE k='fp_version'");
        if (!meta.step() || meta.text(0) != "2" || meta.step() || !meta.ok()) return false;
        auto objects = db.prep(
            "SELECT count(*) FROM sqlite_master WHERE "
            "(type='table' AND name IN ('schema_meta','library_roots','tracks','tracks_fts','artworks','playlists','playlist_items')) OR "
            "(type='index' AND name IN ('tracks_album','tracks_artist','tracks_added','tracks_root','tracks_fp','tracks_nofp','playlist_items_track')) OR "
            "(type='trigger' AND name IN ('tracks_ai','tracks_ad','tracks_au') AND tbl_name='tracks')");
        if (!objects.step() || objects.i64(0) != 17) return false;
        for (auto sql : {
            "SELECT root_id,canonical_path,status,last_seen_at,last_scan_at,scan_gen FROM library_roots LIMIT 0",
            "SELECT rowid,track_id,root_id,rel_path,file_size,mtime_ns,status,corrupt_fail_count,title,artist,album,"
            "album_artist,disc_no,track_no,year,duration_ms,codec,sample_rate_hz,bit_depth,channels,is_lossless,"
            "is_dsd,is_float,audio_offset,audio_bytes,block_align,seek_hint,artwork_hash,credits,musicbrainz_id,isrc,"
            "album_id,artist_id,album_key,artist_key,scan_gen,added_at,change_seq,updated_at,content_fp,missing_since FROM tracks LIMIT 0",
            "SELECT rowid,title,artist,album,album_artist FROM tracks_fts WHERE tracks_fts MATCH 'test' LIMIT 0",
            "SELECT artwork_hash,mime_type,width,height,cache_rel_path,size_bytes,last_accessed_at FROM artworks LIMIT 0",
            "SELECT playlist_id,name,created_at,updated_at FROM playlists LIMIT 0",
            "SELECT playlist_id,position,track_id FROM playlist_items LIMIT 0"
        }) if (!db.prep(sql)) return false;
        return true;
    }, read_pin);
}

bool open_library_db(Db& db, const std::string& path, const std::string& backup_dir, LibraryOpenReport& rep) {
    rep = {};
    auto stop = [&](const std::string& why) {
        rep.error = why;
        log::error("library_db_not_opened", {{"reason", why}, {"rc", int64_t(db.rc())}});
        db.close();
        return false;
    };
    // The copy of a backup that waits to become library.db. It has this name only when it is complete.
    const std::string next = path + ".restore";
    if (file_exists(next)) {
        if (file_exists(path)) fileops::unlink(next.c_str());           // stopped before the damaged file was moved: from the start
        else if (!put_aside(path) || fileops::rename(next.c_str(), path.c_str()) != 0) return stop("no_access");
        else { fileops::sync_dir(dir_of(path)); rep.outcome = "restored_backup"; }
    }
    // schema_version() < 0: the file is something else, or it could not be read just now.
    auto unknown = [&] {
        int e = sqlite3_errcode(db.raw()) & 0xff;
        return std::string(e == SQLITE_OK || e == SQLITE_ROW || e == SQLITE_DONE ? "unknown_layout" : reason_of(e, path));
    };
    bool lost = false;       // library.db is there, but there is nothing in it that can be used
    int version = 0, brc = 0;
    std::string kept;        // see LibraryOpenReport::kept_backups
    std::string from;        // the backup that takes its place
    if (file_exists(path)) {
        if (!may_write_db(path)) return stop("no_access");
        // Look first, change nothing: while keep_wal is on, closing does not even write the -wal back.
        fileops::FileStat wal{};
        const bool has_wal = fileops::stat((path + "-wal").c_str(), &wal) == 0 && wal.st_size > 0;
        auto look = [&] {
            if (!db.open(path, false)) return DbCheck::Failed;
            db.keep_wal(has_wal);
            return db.check();
        };
        DbCheck c = emptied_with_wal(path) ? DbCheck::Damaged : look();
        if (c == DbCheck::Damaged && db.raw()) {
            db.close();
            if (!readable(path) || !readable(path + "-wal")) return stop("read_error");
            c = look();
        }
        if (c == DbCheck::Failed) return stop(reason_of(db.rc(), path));
        if (c == DbCheck::Ok) {
            if (sqlite3_db_readonly(db.raw(), "main") == 1) return stop("no_access");   // a read-only mount, for example
            version = schema_version(db);
            if (version < 0) return stop(unknown());
            if (version > kLibrarySchemaVersion) {   // never downgrade silently
                log::error("library_db_newer_schema", {{"version", int64_t(version)}});
                return stop("newer_version");
            }
        } else {
            log::error("library_db_check_failed", {{"rc", int64_t(db.rc())}});
        }
        // A file without any table is one whose creation stopped half way, unless there was a library before.
        if (c == DbCheck::Damaged || version == 0) {
            if (!best_backup(backup_dir, from, brc)) return stop(reason_of(brc, path));
            lost = c == DbCheck::Damaged || !from.empty();
        }
    }
    if (lost) {
        // The backup is complete on the disk before the damaged file moves, so there is no moment without either.
        db.close();
        if (!from.empty()) {
            Db copy;
            if (!copy_file(from, next) || !copy.open_backup(next) || !copy.quick_check()) {
                copy.close();
                fileops::unlink(next.c_str());
                return stop(reason_of(SQLITE_IOERR, path));
            }
        }
        if (!put_aside(path)) return stop("no_access");
        if (!from.empty()) {
            if (fileops::rename(next.c_str(), path.c_str()) != 0) return stop("no_access");
            fileops::sync_dir(dir_of(path));
            rep.outcome = "restored_backup";
            log::warn("library_db_restored_backup");
        } else {
            log::warn("library_db_moved_broken");
        }
    }
    if (!db.raw()) {
        const bool there = file_exists(path);
        if (!there && !put_aside(path)) return stop("no_access");   // a -wal without its library.db
        if (!db.open(path, !there)) return stop(reason_of(db.rc(), path));
        fileops::chmod(path.c_str(), 0600);
        version = there ? schema_version(db) : 0;
        if (version < 0) return stop(unknown());
        // Deleting library.db is a way to start again, so it starts empty. Its backups are still there, and stay.
        if (!there && !lost && (!best_backup(backup_dir, from, brc) || !from.empty())) {
            for (auto& f : list_backups(backup_dir)) kept += (kept.empty() ? "" : ",") + name_of(f);
            log::warn("library_db_was_missing");
        }
    }
    if (version == 0 && rep.outcome.empty()) rep.outcome = library_put_aside(path).empty() ? "created" : "moved_broken";
    if (version > 0 && version < kLibrarySchemaVersion) {
        // Backup first, checked, or no update at all.
        std::string made;
        Db chk;
        bool ok = backup_library_db(db, backup_dir, "pre_migration", &made) && chk.open_backup(made) &&
                  count_rows(chk, "playlist_items") == count_rows(db, "playlist_items");
        if (!ok) return stop("backup_failed");
    }
    db.keep_wal(false);
    configure_connection(db);
    if (version < kLibrarySchemaVersion) {
        if (!apply_schema(db, version, kept)) { log::error("library_db_migration_failed", {{"from", int64_t(version)}}); return stop("update_failed"); }
        if (version > 0 && rep.outcome.empty()) rep.outcome = "migrated";
    }
    if (!renew_fingerprints(db)) { log::error("library_db_fingerprints_not_renewed"); return stop("update_failed"); }
    kept_backups(db, rep.kept_backups);
    auto& k = rep.kept_backups;
    k.erase(std::remove_if(k.begin(), k.end(), [&](const std::string& n) { return !file_exists(backup_dir + "/" + n); }), k.end());
    rep.need_full_rescan = rep.outcome == "created" || rep.outcome == "moved_broken" || rep.outcome == "restored_backup";
    if (rep.outcome.empty()) rep.outcome = "ok";
    return true;
}

} // namespace fidenne
