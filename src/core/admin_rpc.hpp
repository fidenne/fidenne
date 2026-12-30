// SPDX-License-Identifier: GPL-3.0-only
// Admin RPC over the paired control channel (contract v1.1, PROTOCOL.md §5, ADMIN.md; C-03).
//
// The control dispatcher (control.cpp) runs the common checks in the §5.2 order
// (rate_limited -> unknown_command -> bad_request -> revoked) and then calls
// AdminRpc::handle(), which checks the role (forbidden) and runs the word.
// The same object serves the v1.1 words of the local admin socket (ADMIN.md §8).
//
// Everything the RPC touches outside auth.db and settings.json goes through three
// narrow interfaces so that cards running in parallel can plug in their parts:
//   FolderRoots      library roots, detection, rescans   (RootsAdapter in roots_adapter.hpp puts it
//                    on C-02's RootsService)
//   PairingRequests  approval requests (C-05 owns pair.request; NoPairingRequests until then)
//   ServerOps        listener, sessions, pairing window, media tickets (Server adapter)
#pragma once
#include "authdb.hpp"
#include "settings.hpp"
#include "json.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace fidenne {

using json = nlohmann::json;
struct Core;

// ---------------------------------------------------------------- folders (C-02 seam)
struct FolderRoot {
    std::string root_id;                 // HMAC id of the root (Ids::root_id)
    std::string path;                    // canonical path: CLI socket only, never sent over the network
    std::string state = "online";        // online | offline | unreadable | scanning
    int64_t tracks = 0;
    std::optional<int64_t> last_scan_ms;
    bool auto_added = false;
    bool locked = false;                 // root set by FIDENNE_MUSIC_ROOTS
    std::string reason;
};

struct FolderCandidate {
    std::string path;                    // realpath; never sent over the network
    int64_t est_tracks = 0;
    bool readable = true;
};

struct CandidateList {
    std::vector<FolderCandidate> items;
    bool detecting = false;
    std::optional<int64_t> detected_ms;
};

class FolderRoots {
public:
    virtual ~FolderRoots() = default;
    virtual std::vector<FolderRoot> list() = 0;
    // True when the roots come from FIDENNE_MUSIC_ROOTS: folder management is locked as a whole.
    virtual bool roots_locked() = 0;
    // Detection bases must still be canonical. A link target never replaces a base for browse or add.
    virtual std::vector<std::string> detection_bases() = 0;
    // More bases that were canonical when checked (no link anywhere on the path) and are used exactly as
    // given, never resolved again: a later swap for a link makes every open below them resolve elsewhere
    // and fail the check (core-wire review M1). Desktop-app host: the folders the user added locally.
    virtual std::vector<std::string> root_bases() { return {}; }
    // The walked bases among them (/nas, /srv, ...): the base folder itself is never a root over the
    // network (admin.folders.add -> outside_base); folders below it are. Default: none.
    virtual std::vector<std::string> walked_bases() { return {}; }
    virtual CandidateList candidates(bool refresh) = 0;
    // Adds a root. `realpath` has passed AdminRpc's checks (no exists / overlaps / unreadable /
    // limit / locked). `confine`: a network caller (kept under the bases); false for the local
    // admin socket (shell = admin). Returns "" or an admin.folders.add refusal code (busy when the
    // settings file could not be written).
    virtual std::string add(const std::string& realpath, bool confine, std::string& root_id, bool& scan_started) = 0;
    // Stops that root's scan and deletes its index rows (never the music). "" or a refusal code.
    virtual std::string remove(const std::string& root_id, int64_t& removed_tracks) = 0;
    // root_id empty = every root. started=false when a scan is already running. "" or a refusal code.
    virtual std::string rescan(const std::string& root_id, bool full, bool& started) = 0;
    virtual bool scanning() = 0;
    // New periodic rescan interval; false when it only takes effect after a restart.
    virtual bool set_rescan_interval_min(int minutes) = 0;
};

// ---------------------------------------------------------------- approvals (C-05 seam)
struct PendingRequest {
    std::string request_id, name, platform, sas, peer_class;
    int64_t expires_in_sec = 0;
};

class PairingRequests {
public:
    virtual ~PairingRequests() = default;
    virtual std::vector<PendingRequest> list() = 0;              // revealed requests only
    virtual std::string approve(const std::string& request_id, Role role, std::string& device_id) = 0;   // "" | not_found
    virtual std::string deny(const std::string& request_id) = 0;  // "" | not_found
};

class NoPairingRequests : public PairingRequests {
public:
    std::vector<PendingRequest> list() override { return {}; }
    std::string approve(const std::string&, Role, std::string&) override { return "not_found"; }
    std::string deny(const std::string&) override { return "not_found"; }
};

// ---------------------------------------------------------------- server seam
struct Caller {
    std::string device_id;
    Role role = Role::None;
    uint64_t sid = 0;
    int64_t session_gen = 0;
    bool over_tailscale = false;   // the session arrived from a Tailscale-class peer (self_lockout)
};

struct BoundAddress {
    std::string address;
    std::string cls;               // lan | tailscale
};

class ServerOps {
public:
    virtual ~ServerOps() = default;
    virtual bool serving() = 0;
    virtual int port() = 0;
    virtual std::vector<BoundAddress> bound_addresses() = 0;
    virtual int active_streams() = 0;
    virtual int active_transcodes() = 0;
    virtual std::set<std::string> online_devices() = 0;
    // Network class of each online device: "lan" when one of its control sessions arrived on a LAN
    // listener from a LAN peer, else "tailscale" (Tailscale listener and peer), else "other" (§7.4).
    virtual std::map<std::string, std::string> online_device_classes() { return {}; }
    // Number of open control + media sockets of a device.
    virtual int device_sockets(const std::string& device_id) = 0;
    // Closes every socket of a device (the row is revoked by the caller first); returns the count.
    virtual int close_device(const std::string& device_id) = 0;
    // Opens (or replaces) the add-device window. Returns "" or pairing_locked; code = 12 chars.
    virtual std::string open_pairing(int ttl_sec, Role role, std::string& code) = 0;
    virtual bool close_pairing() = 0;   // true when a window was open
    // Issues a media-plane ticket for a diagnostic bundle (kind=diag). "" | busy | busy_stream.
    virtual std::string issue_diag_ticket(const Caller& c, json& data) = 0;
    // PROTOCOL §6: queues an event in the subscribed sessions / takes devices and pairing from one device.
    virtual void publish(const std::string& /*topic*/, const json& /*data*/) {}
    virtual void restrict_events(const std::string& /*device_id*/) {}
};

// The ServerOps of a running daemon: core.server (null when serving is off). diag_status supplies the
// status document for the bundle (AdminServer::status).
std::unique_ptr<ServerOps> make_server_ops(Core& core, std::function<json()> diag_status);

// ---------------------------------------------------------------- the RPC
struct AdminReply {
    std::string result = "ok";     // ok | accepted | refused
    std::string code;              // refusal code when result == refused
    json data = json::object();
    // device.forget / revoking one's own device: the reply goes out first, then the
    // dispatcher closes every socket of the caller's device.
    bool close_caller_after = false;
};

struct AdminEnv {
    AuthDb* auth = nullptr;
    SettingsStore* settings = nullptr;
    FolderRoots* folders = nullptr;
    ServerOps* server = nullptr;
    PairingRequests* approvals = nullptr;
    std::string core_id;
    std::string host_type = "headless";
    std::string config_dir;
    std::string backup_dir;
    Bytes secret;                  // core secret (folder ids)
    int64_t started_ms = 0;
    int library_schema = 0;
    // Network setting keys whose change needs a restart in this build (reported as restart_required).
    std::set<std::string> restart_keys;
    // Applies changed settings at runtime (network key names). Optional.
    std::function<void(const std::vector<std::string>& keys)> apply_settings;
    std::function<bool()> disk_low;
    std::function<json()> reporting;   // optional local run status, admin.status only
    // Container host self-checks (C-10): returns PROTOCOL.md §5.4 warning names.
    // Set only when host_type == "docker".
    std::function<std::vector<std::string>()> host_warnings;
    std::function<bool()> library_damaged;            // Db::damaged
    std::vector<std::string> library_kept_backups;    // LibraryOpenReport::kept_backups
};

constexpr int kMaxFolders = 32;
constexpr int kBackupKeep = 7;

class AdminRpc {
public:
    explicit AdminRpc(AdminEnv env);

    // Word table: the admin.1 session words of tests/contract/words.json.
    static bool knows(const std::string& cmd);
    static std::vector<std::string> words();
    // Argument schema (PROTOCOL.md §5.2). false -> bad_request.
    static bool args_ok(const std::string& cmd, const json& args);
    static Role min_role(const std::string& cmd);
    // The embedded word spec in words.json shape (contract parity test).
    static json spec(const std::string& cmd);
    static const json& settings_spec();

    // Formats (PROTOCOL.md §5.2): `name` and `core_name`.
    static std::string folder_label(const std::string& path);
    static bool valid_name(const std::string& s);
    static bool valid_core_name(const std::string& s);

    // Runs an admin.1 word for an authenticated caller (after rate / schema / revoked checks).
    AdminReply handle(const Caller& c, const std::string& cmd, const json& args);

    // v1.1 local admin socket words (ADMIN.md §8): folders.*, settings.*, devices.set_role.
    // Returns nullopt for any other command.
    std::optional<json> socket_command(const json& req);

    // Data of the `health` event: the five keys of PROTOCOL §6, counted like admin.health.
    json health_event();

    // Folder ids: HMAC(core_secret, kind ‖ realpath), 26 lower-case Crockford chars.
    std::string folder_id(const char* kind, const std::string& realpath) const;

    // Daily snapshots of auth.db and settings.json into backup_dir, keeping kBackupKeep of each.
    static void snapshot_config(AuthDb& auth, const std::string& settings_json, const std::string& backup_dir);

private:
    AdminReply status();
    AdminReply health();
    struct HealthCounts { int online = 0, offline = 0, unreadable = 0; int64_t tracks = 0, disk_free_mb = -1; json warnings = json::array(); };
    HealthCounts health_counts();
    std::vector<std::string> host_warning_names(bool log_new);
    void announce_device(const char* change, const std::string& device_id);
    AdminReply folders_list();
    AdminReply folders_candidates(const json& args);
    AdminReply folders_browse(const json& args);
    AdminReply folders_add(const json& args);
    AdminReply folders_remove(const json& args);
    AdminReply rescan(const json& args);
    AdminReply devices_list(const Caller& c);
    AdminReply devices_rename(const json& args);
    AdminReply devices_set_role(const Caller& c, const json& args);
    AdminReply devices_revoke(const Caller& c, const json& args);
    AdminReply pairing_open(const json& args);
    AdminReply settings_get(const json& args);
    AdminReply settings_set(const Caller* c, const json& args);
    AdminReply backup_status();

    // Shared by the network and the socket: refusal code or "" (root_id out).
    std::string add_root(const std::string& realpath, bool confine, std::string& root_id, bool& scan_started);
    std::string set_role(const std::string& caller_id, Role caller_role, const std::string& target, Role role, json& data);
    std::optional<std::string> confined_realpath(const std::string& path, std::string& code);
    std::vector<std::string> base_realpaths();
    std::string config_realpath();
    json settings_values(const std::vector<std::string>& keys);
    int64_t last_backup_ms();   // of the library: the backups of the other files say nothing about the playlists
    double cpu_percent();

    AdminEnv env_;
    std::mutex mu_;                               // the caches below
    std::map<std::string, std::string> dir_paths_;   // dir_id -> path as listed (re-resolved on use)
    std::map<std::string, std::string> cand_paths_;  // cand_id -> realpath
    int64_t last_refresh_ms_ = -1;
    struct CpuSample { int64_t mono_ms; double cpu_sec; };
    std::vector<CpuSample> cpu_samples_;
    std::set<std::string> host_logged_;            // host_check warnings already logged
};

} // namespace fidenne
