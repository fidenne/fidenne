// SPDX-License-Identifier: GPL-3.0-only
#include "authdb.hpp"
#include "common/log.hpp"
#include "common/util.hpp"

#include <cstdio>
#include <cstring>
#include <openssl/evp.h>
#include "platform/files.hpp"
#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fidenne {

const char* role_name(Role r) {
    switch (r) {
        case Role::Owner: return "owner";
        case Role::Admin: return "admin";
        case Role::Listener: return "listener";
        default: return "none";
    }
}

std::optional<Role> role_from_name(const std::string& s) {
    if (s == "owner") return Role::Owner;
    if (s == "admin") return Role::Admin;
    if (s == "listener") return Role::Listener;
    return std::nullopt;
}

std::function<bool(int)>& AuthDb::migration_hook() {
    static std::function<bool(int)> h;
    return h;
}

std::function<bool(const char*)>& AuthDb::write_fault_hook() {
    static std::function<bool(const char*)> h;
    return h;
}

namespace {
bool fault(const char* op) { auto& h = AuthDb::write_fault_hook(); return h && h(op); }
}

DbResult AuthDb::classify_locked(const std::string& id) {
    Stmt s = db_.prep("SELECT role, revoked_at FROM paired_devices WHERE device_id=?1");
    s.bind(1, id);
    if (!s.step()) return s.ok() ? DbResult::NotFound : DbResult::Failed;
    if (s.i64(1) != 0) return DbResult::NotFound;
    if (s.text(0) == "owner") return DbResult::Forbidden;
    return DbResult::Failed;   // the row is there and changeable, yet nothing was written
}

namespace {

// Shared by the fresh v2 create step. The v1 -> v2 step reaches the same shape with ALTER TABLE.
const char* kCreateV2 = R"SQL(
CREATE TABLE IF NOT EXISTS schema_meta (k TEXT PRIMARY KEY, v TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS server_identity (
  id INTEGER PRIMARY KEY CHECK (id = 1),
  core_id TEXT NOT NULL,
  p256_priv_pem TEXT NOT NULL,
  p256_pub_fp TEXT NOT NULL,
  core_secret BLOB NOT NULL,
  serve_enabled INTEGER NOT NULL DEFAULT 0,
  created_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS paired_devices (
  device_id TEXT PRIMARY KEY,
  device_pub BLOB NOT NULL,
  device_pub_fp TEXT NOT NULL,
  token_hash TEXT NOT NULL,
  session_gen INTEGER NOT NULL DEFAULT 0,
  created_at INTEGER NOT NULL,
  last_seen_at INTEGER NOT NULL DEFAULT 0,
  revoked_at INTEGER NOT NULL DEFAULT 0,
  role TEXT NOT NULL DEFAULT 'listener',
  name TEXT,
  platform TEXT
);
CREATE UNIQUE INDEX IF NOT EXISTS paired_devices_one_owner ON paired_devices(role) WHERE role = 'owner' AND revoked_at = 0;
CREATE TABLE IF NOT EXISTS pairing_state (
  id INTEGER PRIMARY KEY CHECK (id = 1),
  fail_count INTEGER NOT NULL DEFAULT 0,
  locked_until INTEGER NOT NULL DEFAULT 0
);
INSERT OR IGNORE INTO pairing_state(id) VALUES (1);
)SQL";

std::string dir_of(const std::string& p) {
    size_t i = p.rfind('/');
    return i == std::string::npos ? std::string(".") : (i == 0 ? std::string("/") : p.substr(0, i));
}

bool has_auth_backup(const std::string& dir) {
    bool any = false;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (dirent* e = ::readdir(d)) any = any || (std::strncmp(e->d_name, "auth-", 5) == 0 && std::strstr(e->d_name, ".db"));
        ::closedir(d);
    }
    return any;
}

bool parse_version(const std::string& s, int& out) {
    if (s.empty() || s.size() > 6) return false;
    int v = 0;
    for (char c : s) { if (c < '0' || c > '9') return false; v = v * 10 + (c - '0'); }
    out = v;
    return true;
}

} // namespace

int AuthDb::read_version_locked(bool& has_tables) {
    has_tables = false;
    {
        Stmt s = db_.prep("SELECT count(*) FROM sqlite_master WHERE type='table'");
        if (!s || !s.step()) return -1;
        has_tables = s.i64(0) > 0;
    }
    if (!has_tables) return 0;
    Stmt t = db_.prep("SELECT count(*) FROM sqlite_master WHERE type='table' AND name='schema_meta'");
    if (!t || !t.step() || t.i64(0) != 1) return -1;
    Stmt s = db_.prep("SELECT v FROM schema_meta WHERE k='schema_version'");
    if (!s || !s.step()) return -1;
    int v = 0;
    if (!parse_version(s.text(0), v)) return -1;
    return v;
}

bool AuthDb::create_v2() {
    if (!db_.begin()) return false;
    bool ok = db_.exec(kCreateV2);
    if (ok) {
        Stmt s = db_.prep("INSERT OR REPLACE INTO schema_meta(k, v) VALUES ('schema_version', ?1)");
        s.bind(1, std::to_string(kAuthSchemaVersion));
        s.step();
        ok = s.ok();
    }
    if (!ok) { db_.rollback(); return false; }
    return db_.commit();
}

// v1 -> v2 (PROTOCOL.md §5.1 migration rule): every unrevoked device becomes admin, the one
// seen most recently (ties: paired first) becomes the owner, revoked rows stay listener and
// revoked. Columns are only added, so nothing in a v1 row is lost.
bool AuthDb::migrate_1_to_2() {
    if (!db_.begin()) return false;
    auto& hook = migration_hook();
    const char* steps[] = {
        "ALTER TABLE paired_devices ADD COLUMN role TEXT NOT NULL DEFAULT 'listener'",
        "ALTER TABLE paired_devices ADD COLUMN name TEXT",
        "ALTER TABLE paired_devices ADD COLUMN platform TEXT",
        "UPDATE paired_devices SET role = 'admin' WHERE revoked_at = 0",
        "UPDATE paired_devices SET role = 'owner' WHERE rowid = (SELECT rowid FROM paired_devices WHERE revoked_at = 0 "
        "ORDER BY last_seen_at DESC, created_at ASC, rowid ASC LIMIT 1)",
        "CREATE UNIQUE INDEX IF NOT EXISTS paired_devices_one_owner ON paired_devices(role) WHERE role = 'owner' AND revoked_at = 0",
        "UPDATE schema_meta SET v = '2' WHERE k = 'schema_version'",
    };
    int n = 0;
    for (const char* sql : steps) {
        ++n;
        if (hook && !hook(n)) { db_.rollback(); return false; }
        if (!db_.exec(sql)) { db_.rollback(); return false; }
    }
    if (db_.changes() != 1) { db_.rollback(); return false; }   // the version row must exist
    if (hook && !hook(n + 1)) { db_.rollback(); return false; }
    return db_.commit();
}

bool AuthDb::open_existing(const std::string& path, const std::string& expected_id,
                           EVP_PKEY** key_out, Bytes& secret_out, const platform::InstanceLock* read_pin) {
    std::lock_guard<std::mutex> g(mu_);
    if (!key_out || *key_out || !secret_out.empty() || expected_id.size() != 64) return false;
    std::unique_ptr<EVP_PKEY, decltype(&pkey_free)> key(nullptr, pkey_free);
    std::string secret;
    if (!db_.open_existing_checked(path, kAuthSchemaVersion, [&] {
        auto tables = db_.prep("SELECT count(*) FROM sqlite_master WHERE type='table' AND "
                               "name IN ('schema_meta','server_identity','paired_devices','pairing_state')");
        if (!tables.step() || tables.i64(0) != 4 ||
            !db_.prep("SELECT device_id,device_pub,device_pub_fp,token_hash,session_gen,created_at,last_seen_at,"
                      "revoked_at,role,name,platform FROM paired_devices LIMIT 0")) return false;
        auto index = db_.prep("SELECT 1 FROM pragma_index_list('paired_devices') WHERE "
                              "name='paired_devices_one_owner' AND [unique]=1 AND partial=1");
        if (!index.step()) return false;
        auto state = db_.prep("SELECT id,fail_count,locked_until FROM pairing_state");
        if (!state.step() || state.i64(0) != 1 || state.step() || !state.ok()) return false;
        auto id = db_.prep("SELECT id,core_id,p256_pub_fp,p256_priv_pem,core_secret,serve_enabled,created_at,"
                           "typeof(core_secret) FROM server_identity");
        if (!id.step() || id.i64(0) != 1 || id.text(1) != expected_id || id.text(2) != expected_id ||
            id.text(7) != "blob") return false;
        secret = id.blob(4);
        const auto pem = id.text(3);
        if (secret.size() != 32 || id.step() || !id.ok() || pem.rfind("-----BEGIN PRIVATE KEY-----", 0) != 0 ||
            pem.find("ENCRYPTED") != std::string::npos) return false;
        key.reset(pkey_from_pem(pem));
        if (!key) return false;
        const auto der = pkey_spki_der(key.get());
        std::unique_ptr<EVP_PKEY, decltype(&pkey_free)> pub(pkey_from_spki_der(der), pkey_free);
        if (!pub || spki_fingerprint_hex(der) != expected_id) return false;
        std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(
            EVP_PKEY_CTX_new(key.get(), nullptr), EVP_PKEY_CTX_free);
        return ctx && EVP_PKEY_pairwise_check(ctx.get()) == 1;
    }, read_pin)) return false;
    expected_id_ = expected_id;
    version_ = kAuthSchemaVersion;
    app_host_ = true;   // Managed Windows host always caps stored owners at admin.
    secret_out.assign(secret.begin(), secret.end());
    *key_out = key.release();
    return true;
}

bool AuthDb::open(const std::string& path, const std::string& backup_dir, AuthOpenReport* rep, bool app_host) {
    std::lock_guard<std::mutex> g(mu_);
    expected_id_.clear();
    app_host_ = app_host;
    AuthOpenReport r;
    fileops::FileStat st{};
    const bool empty_file = fileops::stat(path.c_str(), &st) == 0 && st.st_size == 0;
    const std::string dir = backup_dir.empty() ? dir_of(path) + "/backups" : backup_dir;
    // An empty file where devices were paired before is a loss, not a first start: going on would make a new identity.
    if (empty_file && (emptied_with_wal(path) || has_auth_backup(dir))) { log::error("auth_db_empty"); return false; }
    if (!may_write_db(path)) { log::error("auth_db_no_access"); return false; }   // nobody could sign in or pair
    if (!db_.open(path, true)) return false;
    fileops::chmod(path.c_str(), 0600);
    // Check before any write (journal mode and the -wal included): a damaged or newer file stays as it is.
    db_.keep_wal(true);
    DbCheck c = db_.check();
    if (c == DbCheck::Failed) { log::error("auth_db_not_opened", {{"rc", int64_t(db_.rc())}}); db_.close(); return false; }
    if (c == DbCheck::Damaged) {
        // Never replace auth.db automatically: pairing and identity live here.
        log::error("auth_db_check_failed");
        db_.close();
        return false;
    }
    bool has_tables = false;
    int v = read_version_locked(has_tables);
    if (has_tables && v < 1) { log::error("auth_db_version_unreadable"); db_.close(); return false; }
    if (v > kAuthSchemaVersion) {
        log::error("auth_db_too_new", {{"version", int64_t(v)}, {"supported", int64_t(kAuthSchemaVersion)}});
        db_.close();
        return false;
    }
    db_.keep_wal(false);
    configure_connection(db_);
    r.from_version = has_tables ? v : 0;
    if (!has_tables) {
        if (!create_v2()) { log::error("auth_db_create_failed"); db_.close(); return false; }
        r.outcome = "created";
    } else if (v < kAuthSchemaVersion) {
        mkdirs(dir, 0700);
        char name[96];
        std::snprintf(name, sizeof name, "/auth-v%d-premigration-%013lld.db", v, static_cast<long long>(now_unix_ms()));
        std::string bpath = dir + name;
        // Backup first, verified, or no migration at all (fail closed).
        bool backed = db_.backup_to(bpath);
        if (backed) {
            Db chk;
            backed = chk.open(bpath, false) && chk.quick_check();
            if (backed) {
                Stmt a = chk.prep("SELECT count(*) FROM paired_devices");
                Stmt b = db_.prep("SELECT count(*) FROM paired_devices");
                backed = a && b && a.step() && b.step() && a.i64(0) == b.i64(0);
            }
            chk.close();
            fileops::unlink((bpath + "-wal").c_str());
            fileops::unlink((bpath + "-shm").c_str());
        }
        if (!backed) { log::error("auth_db_backup_failed"); db_.close(); return false; }
        r.backup_path = bpath;
        bool ok = true;
        if (v == 1) ok = migrate_1_to_2();
        if (!ok) { log::error("auth_db_migration_failed", {{"from", int64_t(v)}}); db_.close(); return false; }
        r.outcome = "migrated";
        log::info("auth_db_migrated", {{"from", int64_t(v)}, {"to", int64_t(kAuthSchemaVersion)}});
    } else {
        r.outcome = "ok";
    }
    // Claim lockout and approval limits live in memory (C-05). Clear any old v1/v2 pairing_state
    // row once at start so an older version after a downgrade finds no old lock.
    set_pairing_state_locked(0, 0);
    version_ = kAuthSchemaVersion;
    if (rep) *rep = r;
    return true;
}

int AuthDb::schema_version() { std::lock_guard<std::mutex> g(mu_); return version_; }

bool AuthDb::quick_check() { std::lock_guard<std::mutex> g(mu_); return db_.quick_check(); }

bool AuthDb::has_active_device() {
    std::lock_guard<std::mutex> g(mu_);
    Stmt s = db_.prep("SELECT EXISTS(SELECT 1 FROM paired_devices WHERE revoked_at=0)");
    return s.step() && s.i64(0) != 0;
}

bool AuthDb::has_active_owner() {
    std::lock_guard<std::mutex> g(mu_);
    if (app_host_) return false;
    Stmt s = db_.prep("SELECT EXISTS(SELECT 1 FROM paired_devices WHERE revoked_at=0 AND role='owner')");
    return s.step() && s.i64(0) != 0;
}

bool AuthDb::backup_to(const std::string& path) {
    std::lock_guard<std::mutex> g(mu_);
    return db_.backup_to(path);
}

bool AuthDb::load_identity(EVP_PKEY** key_out, std::string& core_id_out, Bytes& secret_out) {
    std::lock_guard<std::mutex> g(mu_);
    Stmt s = db_.prep("SELECT core_id, p256_priv_pem, core_secret FROM server_identity WHERE id=1");
    if (s.step()) {
        EVP_PKEY* k = pkey_from_pem(s.text(1));
        if (!k) return false;
        std::string sec = s.blob(2);
        if (sec.size() != 32) { pkey_free(k); return false; }
        std::string cid = spki_fingerprint_hex(pkey_spki_der(k));
        if (cid != s.text(0)) { pkey_free(k); log::error("identity_mismatch"); return false; }
        if (!expected_id_.empty() && expected_id_ != cid) { pkey_free(k); return false; }
        *key_out = k; core_id_out = cid; secret_out.assign(sec.begin(), sec.end());
        return true;
    }
    if (!expected_id_.empty()) return false;
    EVP_PKEY* k = p256_generate();
    if (!k) return false;
    std::string pem = pkey_to_pem(k);
    std::string cid = spki_fingerprint_hex(pkey_spki_der(k));
    Bytes sec = random_bytes(32);
    Stmt i = db_.prep("INSERT INTO server_identity(id, core_id, p256_priv_pem, p256_pub_fp, core_secret, created_at) VALUES(1,?1,?2,?1,?3,?4)");
    i.bind(1, cid).bind(2, pem).bind_blob(3, sec.data(), sec.size()).bind(4, now_unix_sec());
    i.step();
    if (!i.ok()) { pkey_free(k); return false; }
    log::info("identity_created");
    *key_out = k; core_id_out = cid; secret_out = sec;
    return true;
}

bool AuthDb::insert_device_locked(const std::string& id, const Bytes& pub, const std::string& token_hash, Role role,
                                  const std::optional<std::string>& name, const std::optional<std::string>& platform) {
    Stmt i = db_.prep("INSERT INTO paired_devices(device_id, device_pub, device_pub_fp, token_hash, created_at, role, name, platform) "
                      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8)");
    if (!i) return false;
    i.bind(1, id).bind_blob(2, pub.data(), pub.size()).bind(3, spki_fingerprint_hex(pub)).bind(4, token_hash).bind(5, now_unix_sec())
     .bind(6, role_name(role));
    if (name) i.bind(7, *name); else i.bind_null(7);
    if (platform) i.bind(8, *platform); else i.bind_null(8);
    i.step();
    if (!i.ok()) return false;
    // Also the callback seam for tests (approve_race): runs after the row is written, before commit.
    if (fault("add_device")) return false;
    return true;
}

bool AuthDb::add_device(const std::string& id, const Bytes& pub, const std::string& token_hash, Role role,
                        const std::optional<std::string>& name, const std::optional<std::string>& platform, Role* assigned,
                        bool owner_if_first) {
    std::lock_guard<std::mutex> g(mu_);
    if (app_host_) owner_if_first = false;
    if (role != Role::Admin && role != Role::Listener) role = owner_if_first ? Role::Admin : Role::Listener;
    if (!db_.begin()) return false;
    Role r = role;
    if (owner_if_first) {
        Stmt o = db_.prep("SELECT EXISTS(SELECT 1 FROM paired_devices WHERE revoked_at=0 AND role='owner')");
        if (!o || !o.step()) { db_.rollback(); return false; }
        if (o.i64(0) == 0) r = Role::Owner;
    }
    if (!insert_device_locked(id, pub, token_hash, r, name, platform)) { db_.rollback(); return false; }
    if (!db_.commit()) { db_.rollback(); return false; }
    if (assigned) *assigned = r;
    return true;
}

bool AuthDb::add_owner(const std::string& id, const Bytes& pub, const std::string& token_hash,
                       const std::optional<std::string>& name, const std::optional<std::string>& platform,
                       std::string* previous_owner) {
    std::lock_guard<std::mutex> g(mu_);
    if (app_host_ || fault("add_owner")) return false;
    if (!db_.begin()) return false;
    auto fail = [&]() { db_.rollback(); return false; };
    std::string prev;
    {
        Stmt o = db_.prep("SELECT device_id FROM paired_devices WHERE role='owner' AND revoked_at=0");
        if (!o) return fail();
        if (o.step()) prev = o.text(0);
        if (!o.ok()) return fail();
    }
    if (!prev.empty()) {
        Stmt a = db_.prep("UPDATE paired_devices SET role='admin' WHERE device_id=?1");
        a.bind(1, prev);
        a.step();
        if (!a.ok() || db_.changes() != 1) return fail();
        if (fault("add_owner_demote")) return fail();
    }
    if (!insert_device_locked(id, pub, token_hash, Role::Owner, name, platform)) return fail();
    if (fault("add_owner_commit")) return fail();
    if (!db_.commit()) return fail();
    if (previous_owner) *previous_owner = prev;
    return true;
}

namespace {
const char* kDevCols = "SELECT device_id, device_pub, device_pub_fp, token_hash, session_gen, created_at, last_seen_at, revoked_at, "
                       "role, name, platform FROM paired_devices";
DeviceRow dev_from(Stmt& s, bool app_host) {
    DeviceRow d;
    d.device_id = s.text(0);
    std::string p = s.blob(1);
    d.device_pub.assign(p.begin(), p.end());
    d.device_pub_fp = s.text(2); d.token_hash = s.text(3); d.session_gen = s.i64(4);
    d.created_at = s.i64(5); d.last_seen_at = s.i64(6); d.revoked_at = s.i64(7);
    d.role = role_from_name(s.text(8)).value_or(Role::Listener);   // an unknown value never grants rights
    if (app_host && d.role == Role::Owner) d.role = Role::Admin;
    if (!s.is_null(9)) d.name = s.text(9);
    if (!s.is_null(10)) d.platform = s.text(10);
    return d;
}
}

std::optional<DeviceRow> AuthDb::device(const std::string& id) {
    std::lock_guard<std::mutex> g(mu_);
    std::string sql = std::string(kDevCols) + " WHERE device_id=?1";
    Stmt s = db_.prep(sql.c_str());
    s.bind(1, id);
    if (!s.step()) return std::nullopt;
    return dev_from(s, app_host_);
}

std::vector<DeviceRow> AuthDb::devices() {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<DeviceRow> out;
    std::string sql = std::string(kDevCols) + " ORDER BY created_at, rowid";
    Stmt s = db_.prep(sql.c_str());
    while (s.step()) out.push_back(dev_from(s, app_host_));
    return out;
}

int64_t AuthDb::bump_session(const std::string& id) {
    std::lock_guard<std::mutex> g(mu_);
    Stmt u = db_.prep("UPDATE paired_devices SET session_gen=session_gen+1, last_seen_at=?2 WHERE device_id=?1 AND revoked_at=0");
    u.bind(1, id).bind(2, now_unix_sec());
    u.step();
    bool written = u.ok();
    if (written && db_.changes() != 1) return -1;   // unknown or revoked device
    Stmt s = db_.prep("SELECT session_gen, revoked_at FROM paired_devices WHERE device_id=?1");
    s.bind(1, id);
    if (!s.step()) return -1;
    if (written) return s.i64(0) + unsaved_bumps_;
    // The update failed (FR-REL-06: /config full or read-only). A login only
    // records bookkeeping, so it must not turn a paired device away: hand out a
    // generation in memory, as long as the stored row is still not revoked.
    if (s.i64(1) != 0) return -1;
    log::warn("auth_session_not_saved");
    return s.i64(0) + ++unsaved_bumps_;
}

DbResult AuthDb::revoke(const std::string& id) {
    std::lock_guard<std::mutex> g(mu_);
    if (fault("revoke")) return DbResult::Failed;
    Stmt u = db_.prep("UPDATE paired_devices SET revoked_at=?2, token_hash='' WHERE device_id=?1 AND revoked_at=0 AND (?3 OR role<>'owner')");
    u.bind(3, int(app_host_));
    u.bind(1, id).bind(2, now_unix_sec());
    u.step();
    if (!u.ok()) return DbResult::Failed;
    if (db_.changes() == 1) return DbResult::Ok;
    return classify_locked(id);
}

DbResult AuthDb::set_role(const std::string& id, Role role) {
    if (role != Role::Admin && role != Role::Listener) return DbResult::Forbidden;
    std::lock_guard<std::mutex> g(mu_);
    if (fault("set_role")) return DbResult::Failed;
    Stmt u = db_.prep("UPDATE paired_devices SET role=?2 WHERE device_id=?1 AND revoked_at=0 AND (?3 OR role<>'owner')");
    u.bind(3, int(app_host_));
    u.bind(1, id).bind(2, role_name(role));
    u.step();
    if (!u.ok()) return DbResult::Failed;
    if (db_.changes() == 1) return DbResult::Ok;
    return classify_locked(id);
}

DbResult AuthDb::make_owner(const std::string& to, const std::string& from, std::string* previous_owner) {
    std::lock_guard<std::mutex> g(mu_);
    if (app_host_) return DbResult::Forbidden;
    if (fault("make_owner")) return DbResult::Failed;
    if (!db_.begin()) return DbResult::Failed;
    auto fail = [&](DbResult r) { db_.rollback(); return r; };
    std::string prev;
    {
        Stmt t = db_.prep("SELECT role FROM paired_devices WHERE device_id=?1 AND revoked_at=0");
        t.bind(1, to);
        if (!t.step()) return fail(t.ok() ? DbResult::NotFound : DbResult::Failed);
        bool already = t.text(0) == "owner";
        Stmt o = db_.prep("SELECT device_id FROM paired_devices WHERE role='owner' AND revoked_at=0");
        if (o.step()) prev = o.text(0);
        if (!o.ok()) return fail(DbResult::Failed);
        // The caller's authority is checked here, in the same transaction as the change.
        if (!from.empty() && prev != from) return fail(DbResult::Forbidden);
        if (already) {   // already the owner: nothing to change
            db_.rollback();
            if (previous_owner) previous_owner->clear();
            return DbResult::Ok;
        }
    }
    if (!prev.empty()) {
        Stmt a = db_.prep("UPDATE paired_devices SET role='admin' WHERE device_id=?1");
        a.bind(1, prev);
        a.step();
        if (!a.ok() || db_.changes() != 1) return fail(DbResult::Failed);
    }
    Stmt b = db_.prep("UPDATE paired_devices SET role='owner' WHERE device_id=?1 AND revoked_at=0");
    b.bind(1, to);
    b.step();
    if (!b.ok() || db_.changes() != 1) return fail(DbResult::Failed);
    if (!db_.commit()) return fail(DbResult::Failed);
    if (previous_owner) *previous_owner = prev;
    return DbResult::Ok;
}

DbResult AuthDb::rename(const std::string& id, const std::string& name) {
    std::lock_guard<std::mutex> g(mu_);
    if (fault("rename")) return DbResult::Failed;
    Stmt u = db_.prep("UPDATE paired_devices SET name=?2 WHERE device_id=?1 AND revoked_at=0");
    u.bind(1, id).bind(2, name);
    u.step();
    if (!u.ok()) return DbResult::Failed;
    if (db_.changes() == 1) return DbResult::Ok;
    DbResult r = classify_locked(id);
    return r == DbResult::Forbidden ? DbResult::Failed : r;   // the owner can be renamed: no row changed = failure
}

void AuthDb::get_pairing_state(int& fc, int64_t& lu) {
    std::lock_guard<std::mutex> g(mu_);
    Stmt s = db_.prep("SELECT fail_count, locked_until FROM pairing_state WHERE id=1");
    if (s.step()) { fc = int(s.i64(0)); lu = s.i64(1); } else { fc = 0; lu = 0; }
}
void AuthDb::set_pairing_state_locked(int fc, int64_t lu) {
    Stmt s = db_.prep("UPDATE pairing_state SET fail_count=?1, locked_until=?2 WHERE id=1");
    s.bind(1, int64_t(fc)).bind(2, lu);
    s.step();
}
void AuthDb::set_pairing_state(int fc, int64_t lu) {
    std::lock_guard<std::mutex> g(mu_);
    set_pairing_state_locked(fc, lu);
}

} // namespace fidenne
