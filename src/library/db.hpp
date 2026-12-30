// SPDX-License-Identifier: GPL-3.0-only
// Thin SQLite wrapper plus library.db lifecycle: open, quick_check, restore
// from backup, put a damaged file aside, migrate with a backup first (FR-REL-04/05).
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

struct sqlite3;
struct sqlite3_stmt;

namespace fidenne {

namespace platform { class InstanceLock; }

struct DbState {
    bool in_tx = false;                // between begin() and commit() or rollback()
    std::atomic<int64_t> corrupt{0};   // how often a statement was told that the file is damaged
    std::atomic<int> doubt{0};         // 0 none, 1 a statement or a backup met damage, 2 look() has confirmed it
};

class Stmt {
public:
    Stmt() = default;
    Stmt(sqlite3* db, sqlite3_stmt* s, DbState* st = nullptr) : db_(db), s_(s), st_(st) {}
    Stmt(Stmt&& o) noexcept : db_(o.db_), s_(o.s_), st_(o.st_), ok_(o.ok_) { o.s_ = nullptr; }
    Stmt& operator=(Stmt&& o) noexcept;
    ~Stmt();
    explicit operator bool() const { return s_ != nullptr; }

    Stmt& bind(int i, int64_t v);
    Stmt& bind(int i, int v) { return bind(i, int64_t(v)); }
    Stmt& bind(int i, std::string_view text);
    Stmt& bind(int i, const char* text) { return bind(i, std::string_view(text)); }
    Stmt& bind(int i, const std::string& text) { return bind(i, std::string_view(text)); }
    Stmt& bind_blob(int i, const void* p, size_t n);
    Stmt& bind_null(int i);

    // true when a row is available; false when done or on error (see ok()). A read that ends with !ok() has not seen
    // everything: never act on it as if it had.
    bool step();
    bool ok() const { return ok_; }
    void reset();

    int64_t i64(int c) const;
    std::string text(int c) const;
    std::string blob(int c) const;
    bool is_null(int c) const;

private:
    sqlite3* db_ = nullptr;
    sqlite3_stmt* s_ = nullptr;
    DbState* st_ = nullptr;
    bool ok_ = true;
};

// What quick_check says about a file. Damaged is only what SQLite itself calls so. Failed (full disk, lock, permission,
// read error) says nothing about the file.
enum class DbCheck { Ok, Damaged, Failed };

class Db {
public:
    Db() = default;
    Db(const Db&) = delete;
    Db& operator=(const Db&) = delete;
    ~Db();
    bool open(const std::string& path, bool create);
    // Fresh handle only. Caller holds the profile lock for the entire lifetime.
    // A read_pin requests immutable inspection only, never a writable fallback.
    bool open_existing_checked(const std::string& path, int version, const std::function<bool()>& validate,
                               const platform::InstanceLock* read_pin = nullptr);
    bool open_backup(const std::string& path);   // read-only, leaves no file next to it
    void close();
    bool exec(const char* sql);
    Stmt prep(const char* sql);
    // Configure once before scanning/listening. Only the connection's TEMP schema changes.
    bool restrict_roots(const std::vector<std::pair<std::string, std::string>>& roots, bool managed = false);
    bool admit_root(const std::string& id, const std::string& path);  // scanner addition under the library lock
    Stmt shared_read(const char* sql);   // SELECTs visible to clients and cross-root comparisons
    bool restricted() const { return restricted_; }
    int64_t last_rowid() const;
    int changes() const;
    std::string errmsg() const;
    DbCheck check();
    bool quick_check() { return check() == DbCheck::Ok; }
    int rc() const { return rc_; }   // the SQLite code of the last open() or check()
    void keep_wal(bool on);          // on: closing leaves the -wal as it is
    bool backup_to(const std::string& path);
    sqlite3* raw() const { return h_; }
    // On a full disk SQLite takes back the whole transaction by itself. Until commit() or rollback() no later write of it
    // is done then: it would be saved alone. commit() == false: nothing of the transaction was saved, and none is open.
    bool begin();
    bool commit();
    void rollback();
    // The statements of the calling thread that failed (except for a broken constraint). Of this thread only: a client that
    // asks for something unreadable must not end a scan.
    static int64_t errors();
    // The file is damaged, or may be: what is written now may be gone after the next start, which puts a damaged library
    // aside. Such an edit is refused. look() decides: it checks the file through a connection of its own, so nobody waits
    // for it. `stop` ends it early (then nothing changes).
    bool in_doubt() const { return st_.doubt != 0; }
    bool wants_look() const { return st_.doubt == 1; }
    bool damaged() const { return st_.doubt == 2; }
    void suspect() { ++st_.corrupt; int none = 0; st_.doubt.compare_exchange_strong(none, 1); }
    DbCheck look(const std::string& path, const std::atomic<bool>* stop = nullptr);
    DbCheck look(const std::string& path, std::function<bool()> stop);
    // on: a commit is on the disk before commit() returns, also when the power goes; off: up to some seconds later. For
    // what a person did; a scan can be done again. Outside of a transaction only.
    void wait_for_disk(bool on);
private:
    sqlite3* h_ = nullptr;
    bool restricted_ = false;
    bool managed_ = false;
    DbState st_;
    int rc_ = 0;
};

// 1: 0.1.x. 2: tracks.content_fp and missing_since (a vanished file keeps its row and its id).
constexpr int kLibrarySchemaVersion = 2;

struct LibraryOpenReport {
    std::string outcome;   // ok | created | restored_backup | moved_broken | migrated
    bool need_full_rescan = false;
    std::string error;     // why it did not open: disk_full | in_use | no_access | read_error | newer_version | unknown_layout |
                           // backup_failed | update_failed
    // library.db was missing at some start although there were backups, and an empty one was made: the names of these
    // backups. They are never rotated out, because the playlists may be in them (kept in schema_meta).
    std::vector<std::string> kept_backups;
};

// Managed startup only. No creation, restoration, migration or fingerprint reset.
bool open_existing_library_db(Db& db, const std::string& path, const platform::InstanceLock* read_pin = nullptr);

// Opens /config/library.db. A damaged one is put aside as library.db.broken-<UTC time> with its -wal and -shm, never over
// another one, and the newest good backup takes its place (none: an empty library, rebuilt from the music files). Any
// other trouble is no damage: false with rep.error, and no file has changed. Never touches auth.db.
bool open_library_db(Db& db, const std::string& path, const std::string& backup_dir, LibraryOpenReport& rep);
// The names of the damaged ones that are still there, oldest first.
std::vector<std::string> library_put_aside(const std::string& path);
// library.db cannot be new when it is empty and its -wal is not: SQLite would delete the -wal.
bool emptied_with_wal(const std::string& path);
// false: the file, its -wal or its -shm is there and this user may not write it. Asked before SQLite opens it: SQLite would
// open it read-only and leave a -wal and -shm behind that stay read-only when the permission has been put right.
bool may_write_db(const std::string& path);
// Take a rolling backup. Rotation: rotate_backups with 3. A copy that is not a good library.db (it was damaged while the
// Core ran) is no backup: false, and the older ones stay.
bool backup_library_db(Db& db, const std::string& backup_dir, const char* reason, std::string* made = nullptr);
// Keeps the newest `keep` files that have rows in `table` and as many without any: the backups of a new or emptied
// database never push out those with something in them. A file that cannot be read stays. `files`: oldest first.
void rotate_backups(const std::vector<std::string>& files, const char* table, size_t keep);
void configure_connection(Db& db);

} // namespace fidenne
