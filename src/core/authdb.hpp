// SPDX-License-Identifier: GPL-3.0-only
// auth.db: server identity, core secret, paired devices (with roles), pairing lockout.
// Physically separate from library.db (FR-LIB-09) and never overwritten by
// library recovery (FR-REL-05).
//
// Schema versions (schema_meta.schema_version):
//   1  v1.0: server_identity, paired_devices, pairing_state.
//   2  v1.1 (C-03): paired_devices gains role / name / platform and a partial unique
//      index that allows at most one unrevoked owner (PROTOCOL.md §5.1).
//
// Version bump rule (for C-05 and later cards):
//   - A new table or index that old code never reads may be added with
//     CREATE ... IF NOT EXISTS inside the current version's create step; no bump.
//   - Any change to an existing table (new column, new constraint, changed meaning
//     of a value) bumps kAuthSchemaVersion by one and adds one migrate step
//     N-1 -> N to AuthDb::migrate(). Steps run in order, each in its own
//     transaction that also writes the new version, so a crash leaves the file at
//     the last committed version and the next start resumes from there.
//   - Before the first step of a start, a verified copy of the file is written to
//     the backup directory (auth-v<from>-premigration-<ms>.db); if that copy
//     cannot be made, the Core refuses to start (fail closed).
//   - A file whose version is newer than kAuthSchemaVersion, unreadable, or
//     failing quick_check is never touched: open() fails and the daemon exits.
#pragma once
#include "library/db.hpp"
#include "net/tls.hpp"

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace fidenne {

constexpr int kAuthSchemaVersion = 2;

// PROTOCOL.md §5.1. Ordered: a caller may run a word when its role >= the word's minimum.
enum class Role { None = 0, Listener = 1, Admin = 2, Owner = 3 };
const char* role_name(Role r);
std::optional<Role> role_from_name(const std::string& s);

// Result of a write to a device row. Failed = the statement could not be written (full or
// read-only /config, I/O error); callers answer `busy` (coordinator decision on contract ask 2).
enum class DbResult { Ok, NotFound, Forbidden, Failed };

struct DeviceRow {
    std::string device_id, device_pub_fp, token_hash;
    Bytes device_pub;
    int64_t session_gen = 0, created_at = 0, last_seen_at = 0, revoked_at = 0;
    Role role = Role::Listener;
    std::optional<std::string> name, platform;   // null for v1 devices
};

struct AuthOpenReport {
    std::string outcome;        // created | ok | migrated
    int from_version = 0;       // version found on disk (0 = new file)
    std::string backup_path;    // pre-migration copy, when one was taken
};

class AuthDb {
public:
    // backup_dir: where the pre-migration copy goes (default: <dir of path>/backups).
    bool open(const std::string& path, const std::string& backup_dir = "", AuthOpenReport* rep = nullptr, bool app_host = false);
    // Managed Core only. Hold the profile lock and use these outputs directly.
    // Requires a fresh handle. On failure no identity is returned.
    bool open_existing(const std::string& path, const std::string& expected_id,
                       EVP_PKEY** key_out, Bytes& secret_out, const platform::InstanceLock* read_pin = nullptr);
    int schema_version();
    // Loads or creates the P-256 identity and the 32-byte core secret.
    bool load_identity(EVP_PKEY** key_out, std::string& core_id_out, Bytes& secret_out);
    // Adds a device. When no unrevoked owner exists and owner_if_first is true the
    // device becomes the owner (PROTOCOL.md §7.2: a code pairing on an unclaimed Core
    // claims it), otherwise it gets `role` (never Owner). On an app host
    // owner_if_first is false: no device ever becomes owner. One transaction; the
    // assigned role is returned.
    bool add_device(const std::string& device_id, const Bytes& device_pub, const std::string& token_hash,
                    Role role = Role::Admin, const std::optional<std::string>& name = std::nullopt,
                    const std::optional<std::string>& platform = std::nullopt, Role* assigned = nullptr,
                    bool owner_if_first = true);
    // The device becomes the owner; the owner before it, if any, becomes admin. One transaction:
    // there is never none and never two.
    bool add_owner(const std::string& id, const Bytes& pub, const std::string& token_hash, const std::optional<std::string>& name,
                   const std::optional<std::string>& platform, std::string* previous_owner);
    std::optional<DeviceRow> device(const std::string& device_id);
    std::vector<DeviceRow> devices();
    // Returns the new session generation, or -1.
    int64_t bump_session(const std::string& device_id);
    // Revokes an unrevoked device. The owner is never revoked: the guard is part of the UPDATE, so an
    // ownership transfer that lands between a caller's check and this write cannot leave the Core
    // without an owner (§5.1). NotFound = unknown or already revoked; Forbidden = the owner.
    DbResult revoke(const std::string& device_id);
    // Admin/listener only; an owner row is never changed here (Forbidden; use make_owner).
    DbResult set_role(const std::string& device_id, Role role);
    // Makes `to` (unrevoked) the owner; the current unrevoked owner, if any, becomes admin in the
    // same transaction (owner transfer, PROTOCOL.md §5.1). A non-empty `from` must still be the
    // owner inside that transaction (Forbidden otherwise): a stale owner cannot transfer twice.
    // An empty `from` is the shell (host access). previous_owner gets the demoted id or "".
    DbResult make_owner(const std::string& to, const std::string& from = std::string(), std::string* previous_owner = nullptr);
    DbResult rename(const std::string& device_id, const std::string& name);
    void get_pairing_state(int& fail_count, int64_t& locked_until);
    void set_pairing_state(int fail_count, int64_t locked_until);
    bool quick_check();
    // True when a paired device that is not revoked exists (one indexed EXISTS query).
    bool has_active_device();
    // PROTOCOL.md §5.1 "claimed": an unrevoked owner exists.
    bool has_active_owner();
    // Consistent copy of the open database (SQLite online backup), 0600.
    bool backup_to(const std::string& path);

    // Tests only: called between migration statements with the step number; returning
    // false aborts the migration (as a crash before commit would).
    static std::function<bool(int)>& migration_hook();
    // Tests only: returning true makes the next device-row write report Failed (as a full disk would).
    static std::function<bool(const char* op)>& write_fault_hook();

private:
    bool create_v2();
    bool migrate_1_to_2();
    int read_version_locked(bool& has_tables);
    DbResult classify_locked(const std::string& device_id);   // after an UPDATE that changed no row
    bool insert_device_locked(const std::string& id, const Bytes& pub, const std::string& token_hash, Role role,
                              const std::optional<std::string>& name, const std::optional<std::string>& platform);
    void set_pairing_state_locked(int fail_count, int64_t locked_until);
    Db db_;
    std::mutex mu_;
    int version_ = 0;
    // The app owns the host. A legacy owner's stored role remains intact until
    // an explicit revoke or role change, and grants at most admin while in app mode.
    std::string expected_id_;
    bool app_host_ = false;
    // Added to the stored generation when the login bookkeeping cannot be
    // written (full /config, I/O error), so each session still gets its own
    // generation without a disk write. Process lifetime only.
    int64_t unsaved_bumps_ = 0;
};

} // namespace fidenne
