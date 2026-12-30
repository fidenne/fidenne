// SPDX-License-Identifier: GPL-3.0-only
// fidenne-cored: headless FIDENNE Core daemon.
#include "core/admin.hpp"
#include "core/run_status.hpp"
#include "core/admin_rpc.hpp"   // C-03
#include "core/host_checks.hpp"   // C-10: Docker host self-checks
#include "core/roots_adapter.hpp"   // core-wire: admin folders on C-02's roots
#include "core/core.hpp"
#include "core/server.hpp"
#include "core/settings.hpp"
#include "daemon/existing_startup.hpp"
#include "common/log.hpp"
#include "common/util.hpp"
#include "net/mdns.hpp"   // C-06
#include "net/iface.hpp"   // C-10: eligible addresses for host self-checks
#include "library/roots.hpp"   // C-02

#include "platform/signal.hpp"
#include "platform/proc.hpp"
#include <cstdlib>
#include "platform/power.hpp"
#include "platform/ipc.hpp"
#include "json.hpp"
#include <algorithm>
#include <csignal>
#include <limits.h>
#include "platform/files.hpp"
#include "platform/fspath.hpp"
#ifndef _WIN32
#include <dirent.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace fidenne;

namespace {

std::string exe_dir() {
    const auto path = platform::self_exe_path();   // Darwin uses _NSGetExecutablePath, not /proc.
    if (!platform::is_absolute_path(path)) return {};
    return path.substr(0, path.find_last_of("/\\") + 1);
}

int64_t free_mb(const std::string& dir) {
    struct statvfs s{};
    if (fileops::statvfs(dir.c_str(), &s) != 0) return -1;
    return int64_t(uint64_t(s.f_bavail) * s.f_frsize / (1024 * 1024));
}

void delete_rotated_logs(const std::string& dir) {
    for (int i = 4; i >= 1; --i) fileops::unlink((dir + "/core.log." + std::to_string(i)).c_str());
}

// FR-REL-06: shrink art cache -> drop rotated logs -> pause scans + warn. Never crash.
void disk_guard(Core& c) {
    int64_t mb = free_mb(c.cfg.config_dir);
    c.health.disk_free_mb = mb;
    if (mb < 0) return;
    if (mb < 256) {
        if (!c.health.disk_warning) log::warn("disk_low", {{"free_mb", mb}});
        c.art->shrink_to(c.art->total_bytes() / 2);
        delete_rotated_logs(c.cfg.log_dir());
        c.scanner->set_paused(true);
        c.health.disk_warning = true;
    } else if (mb > 512 && c.health.disk_warning) {
        c.health.disk_warning = false;
        c.scanner->set_paused(false);
        c.scanner->request_scan(ScanTrigger::Automatic);
        log::info("disk_ok", {{"free_mb", mb}});
    }
}

// Nothing on the disk was changed when one of these is shown (open_library_db).
const char* library_advice(const std::string& why) {
    if (why == "disk_full") return "The disk of the config folder is full. Free some space (at least 100 MB) and start again.";
    if (why == "in_use") return "Another program holds it. Does a second FIDENNE Core run on the same config folder?";
    if (why == "no_access") return "This user may not read or write it or one of its backups. Check the owner and the permissions of the config folder.";
    if (why == "read_error") return "The disk reported an error while reading it or one of its backups. Check the disk before anything else.";
    if (why == "newer_version") return "A newer FIDENNE Core wrote it. Install that version again, or restore an older file from the folder backups.";
    if (why == "backup_failed") return "Its update needs a backup first, and that could not be written. Is the disk full?";
    if (why == "update_failed") return "Its update did not finish and was taken back. Is the disk full?";
    return "It is not a library of FIDENNE Core, or its version cannot be read.";
}

} // namespace

static int run_ordinary(int argc, char** argv) {
    platform::install_stop_handlers();
#ifdef _WIN32
    struct FinishStop { ~FinishStop() { platform::stop_finished(); } } finish;
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 1;
    struct WinsockCleanup { ~WinsockCleanup() { WSACleanup(); } } winsock;
#endif
    std::vector<std::string> warnings;
    platform::InstanceLock instance_lock;
    Core core;
    core.cfg = Config::from_env(&warnings);
    core.exe_dir = exe_dir();
    if (core.exe_dir.empty() || core.cfg.config_dir.empty()) return 1;
    // A managed sidecar must never inherit a previous share, a default config
    // directory or an old serve switch when its launcher drops an environment key.
#if defined(_WIN32) || defined(__APPLE__)
    const bool managed = core.cfg.host_type == "app";
#else
    // Linux also has a standalone CLI-managed profile without a supervisor.
    const bool managed = core.cfg.host_type == "app" && std::getenv("FIDENNE_PARENT_PID");
#endif
    if (managed) {
        const auto& c = core.cfg;
        if (c.parent_pid <= 0) return 6;
        const auto* explicit_dir = std::getenv("FIDENNE_CONFIG_DIR");
        if (!explicit_dir || !*explicit_dir || !platform::is_absolute_path(c.config_dir) ||
            c.music_roots.empty() || std::any_of(c.music_roots.begin(), c.music_roots.end(), [](const auto& p) {
                return !platform::is_absolute_path(p);
            }) || std::find(c.env_locked.begin(), c.env_locked.end(), "serve_enabled") == c.env_locked.end()) {
            std::fprintf(stderr, "fidenne-cored: incomplete app host configuration\n");
            return 1;
        }
    }
    core.health.started_ms = now_unix_ms();
    const Config& cfg = core.cfg;

#ifndef _WIN32
    ::umask(0077);
#endif
    if (!mkdirs(cfg.config_dir, 0700)) { std::fprintf(stderr, "fidenne-cored: cannot create config dir\n"); return 1; }
    bool lock_busy = false;
    const bool lock_taken = instance_lock.take(cfg.config_dir + "/core.lock", &lock_busy);
    if (!lock_taken && lock_busy) {
        std::fprintf(stderr, "fidenne-cored: already running with this config folder\n");
        return 5;
    }
    for (auto& d : {cfg.log_dir(), cfg.run_dir(), cfg.backup_dir(), cfg.art_dir(), cfg.diag_dir()}) mkdirs(d, 0700);
    log::init(cfg.log_dir(), cfg.log_stderr);
    if (!lock_taken) log::warn("instance_lock_unsupported");
    for (auto& w : warnings) log::warn("config_warning", {{"key", log::word(w)}});
    if (core.cfg.parent_pid > 0 && !platform::stop_with_parent(core.cfg.parent_pid)) {
        log::warn("parent_gone", {{"pid", core.cfg.parent_pid}});
        return 6;
    }
    if (core.cfg.host_type == "app") platform::lower_priority();
    // Effective settings: default (by host type) < settings.json < env (locked).
    SettingsStore settings(cfg.settings_json(), cfg);
    SettingsLoadReport srep = settings.load();
    if (srep.unreadable) {   // going on with defaults would lose the music folders at the next save
        log::error("settings_unreadable");
        std::fprintf(stderr, "fidenne-cored: settings.json cannot be read and nothing was changed. Check its owner, its permissions and the disk.\n");
        return 3;
    }
    for (auto& w : srep.warnings) log::warn("settings_warning", {{"key", log::word(w)}});
    settings.apply(core.cfg);
    core.live.load(core.cfg);   // C-03: runtime copies of the admin settings
    {
        std::string locked;
        EffectiveSettings eff = settings.effective();
        for (int i = 0; i < kSettingCount; ++i)
            if (eff.locked[i]) locked += (locked.empty() ? "" : ",") + std::string(setting_name(SettingKey(i)));
        log::info("settings_effective", {{"file", int64_t(srep.file_found)}, {"serve", int64_t(eff.serve_enabled)},
                  {"mdns", int64_t(eff.mdns_enabled)}, {"status_page", int64_t(eff.status_page_enabled)},
                  {"port", int64_t(eff.port)}, {"locked", log::word(locked)},
                  {"roots_locked", int64_t(settings.roots_locked())}});
    }
    log::info("core_starting", {{"version", std::string(kVersion)}, {"serve", int64_t(cfg.serve_enabled)}, {"port", int64_t(cfg.port)}});

    // C-03: auth.db schema v2. A v1 file is backed up, then migrated; a damaged or newer file stops the Core.
    AuthOpenReport arep;
    if (!core.auth.open(cfg.auth_db(), cfg.backup_dir(), &arep, cfg.host_type == "app")) {
        log::error("auth_db_open_failed");
        std::fprintf(stderr, "fidenne-cored: auth.db (identity and paired devices) was not opened and nothing was changed. The log line before the last one says why.\n");
        return 2;
    }
    log::info("auth_db_open", {{"outcome", arep.outcome}, {"from_version", int64_t(arep.from_version)}});
    if (!core.auth.load_identity(&core.identity, core.core_id, core.secret)) { log::error("identity_load_failed"); return 2; }

    LibraryOpenReport rep;
    if (!open_library_db(core.lib_db, cfg.library_db(), cfg.backup_dir(), rep)) {
        log::error("library_db_open_failed", {{"reason", rep.error}});
        std::fprintf(stderr, "fidenne-cored: library.db was not opened and nothing was changed. %s\n", library_advice(rep.error));
        return 3;
    }
    core.health.library_db_outcome = rep.outcome;
    core.health.library_kept_backups = rep.kept_backups;
    log::info("library_db_open", {{"outcome", rep.outcome}});

    core.ids = std::make_unique<Ids>(core.secret);
#ifdef _WIN32
    core.worker = std::make_unique<WorkerClient>(core.exe_dir + "fidenne-scan-worker.exe");
#else
    core.worker = std::make_unique<WorkerClient>(core.exe_dir + "fidenne-scan-worker");
#endif
    core.art = std::make_unique<ArtCache>(core.lib_db, core.lib_mu, cfg.art_dir(), int64_t(cfg.art_cache_mb) * 1024 * 1024);
    // C-02: roots = FIDENNE_MUSIC_ROOTS (locked) or settings.json; auto-detection below. The admin RPC reaches them through RootsAdapter.
    core.cfg.music_roots = RootsService::initial_roots(settings);   // diag reads the count
    {   // Returning from env roots to settings must also hide stale rows before any client connects.
        std::vector<std::pair<std::string, std::string>> shared;
        for (const auto& path : core.cfg.music_roots) shared.emplace_back(core.ids->root_id(path), path);
        if (!core.lib_db.restrict_roots(shared, !settings.roots_locked())) { log::error("library_share_setup_failed"); return 3; }
    }
    core.scanner = std::make_unique<Scanner>(core.lib_db, core.lib_mu, *core.ids, *core.worker, *core.art, core.cfg.music_roots);
    core.library = std::make_unique<Library>(core.lib_db, core.lib_mu);

    RootsService roots(*core.scanner, *core.ids, settings, RootsOptions::for_host(cfg.host_type));   // C-02 (pins the roots first)
    disk_guard(core);
    core.scanner->start(rep.need_full_rescan, cfg.rescan_interval_min, cfg.root_probe_sec);
    if (!roots.locked()) roots.start_detection();   // C-02: first run adds the one strong candidate

    // ---- C-03: admin RPC (roles, admin.* words, v1.1 socket words), ready before the listener starts.
    core.settings = &settings;
    AdminServer admin(core);
    RootsAdapter folder_roots(roots, *core.scanner, cfg.host_type);   // admin.folders.* / admin.rescan on C-02's RootsService
    NoPairingRequests no_requests;
    // C-05: the Server owns the approval book; construct it before AdminEnv so approvals() is available there.
    if (cfg.serve_enabled) core.server = std::make_unique<Server>(core);
    auto server_ops = make_server_ops(core, [&admin] { return admin.status(); });
    // C-06 DNS-SD (PROTOCOL.md 짠8.1): settings mdns_enabled (C-01; FIDENNE_MDNS_ENABLED, alias FIDENNE_BONJOUR_ENABLED).
    // Rebuilt when admin.settings changes discovery or the name.
    std::mutex mdns_mu;
    std::unique_ptr<mdns::Advertiser> advertiser;
    auto mdns_options = [&core] {
        mdns::Options mo;
        mo.enabled = core.server && core.settings->effective().mdns_enabled;
        mo.instance = core.settings->effective().name;
        mo.port = uint16_t(core.cfg.port);
        mo.core_id = core.core_id;
        mo.host_type = core.cfg.host_type;
        mo.refresh_sec = core.cfg.iface_poll_sec;
        mo.bound_ips = [&core] { return core.server->bound_ips(); };
        mo.claimed = [&core] { return core.claimed(); };
        return mo;
    };
    RunStatus run_status;
    AdminEnv aenv;
    aenv.auth = &core.auth;
    aenv.settings = &settings;
    aenv.folders = &folder_roots;
    aenv.server = server_ops.get();
    aenv.approvals = core.server ? static_cast<PairingRequests*>(&core.server->approvals())
                                 : static_cast<PairingRequests*>(&no_requests);
    aenv.core_id = core.core_id;
    aenv.host_type = cfg.host_type;
    aenv.config_dir = cfg.config_dir;
    aenv.backup_dir = cfg.backup_dir();
    aenv.secret = core.secret;
    aenv.started_ms = core.health.started_ms;
    aenv.library_schema = kLibrarySchemaVersion;
    aenv.restart_keys = {};   // every admin setting applies live (rescan_interval_min retimes the scanner)
    aenv.library_damaged = [&core] { return core.lib_db.damaged(); };
    aenv.library_kept_backups = rep.kept_backups;
    aenv.disk_low = [&core] { return bool(core.health.disk_warning); };
    aenv.reporting = [&core, &run_status] {
        return run_status.snapshot(core.scanner->progress().errors > 0, core.worker->restarts() > 0,
                                   core.health.disk_warning.load());
    };
    if (cfg.docker) {
        // C-10 (PROTOCOL.md 짠5.4): container self-checks on the current folders and addresses.
        const std::string host_config_dir = cfg.config_dir;
        aenv.host_warnings = [&roots, host_config_dir]() {
            HostCheckEnv hc;
            hc.config_dir = host_config_dir;
            for (const RootInfo& r : roots.list()) hc.roots.push_back(r.path);
            hc.addrs = eligible_local_addrs(true);
            return host_warnings(hc);
        };
    }
    // Live apply: atomics in core.live (read by the session/listener threads), one mutex so two
    // admin.settings.set calls cannot interleave (the mDNS rebuild in particular). core.cfg is not written.
    std::mutex apply_mu;
    aenv.apply_settings = [&](const std::vector<std::string>& keys) {
        std::lock_guard<std::mutex> ag(apply_mu);
        EffectiveSettings e = settings.effective();
        bool page = false, disc = false;
        for (auto& k : keys) {
            if (k == "max_streams") core.live.max_streams.store(e.max_streams);
            else if (k == "max_transcodes") core.live.max_transcodes.store(e.max_transcodes);
            else if (k == "art_cache_mb") { core.live.art_cache_mb.store(e.art_cache_mb); core.art->set_cap(int64_t(e.art_cache_mb) * 1024 * 1024); }
            else if (k == "bind_mode") { core.live.bind_mode.store(int(e.bind_mode)); if (core.server) core.server->rebind_now(); }
            else if (k == "rescan_interval_min") {
                core.live.rescan_interval_min.store(e.rescan_interval_min);
                folder_roots.set_rescan_interval_min(e.rescan_interval_min);   // next periodic pass from now; 0 = off
            }
            else if (k == "status_page") page = true;
            else if (k == "discovery") disc = true;
            else if (k == "name") page = disc = true;
        }
        if (page && core.server) {
            StatusPageOptions sp;
            sp.enabled = e.status_page_enabled;
            sp.name = e.name;
            core.server->set_status_page(sp);
        }
        if (disc) {
            std::lock_guard<std::mutex> g(mdns_mu);
            if (advertiser) advertiser->stop();
            advertiser = std::make_unique<mdns::Advertiser>(mdns_options());
            advertiser->start();
        }
    };
    AdminRpc admin_rpc(aenv);
    core.admin_rpc = &admin_rpc;
    if (cfg.docker) (void)admin_rpc.health_event();   // C-10: run host self-checks once at start
    // ---- end C-03

    if (cfg.serve_enabled) {
        {   // C-07 LAN status page: setting status_page (C-01; headless default on), named by the setting name.
            StatusPageOptions sp;
            sp.enabled = cfg.status_page_enabled;
            sp.name = settings.effective().name;
            core.server->set_status_page(sp);
        }
        if (!core.server->start()) { log::error("server_start_failed"); return 4; }
    } else {
        log::info("serve_disabled");   // FR-AUTH-06: no listener unless explicitly enabled
    }
    if (core.server && cfg.host_type != "app") {
        std::string claim_path = cfg.config_dir + "/claim";
        fileops::FileStat st{};
        if (fileops::lstat(claim_path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) {
            core.server->open_claim(true);
        } else if (!core.claimed()) {
            core.server->open_claim(false);
        }
    }

    {
        std::lock_guard<std::mutex> g(mdns_mu);
        advertiser = std::make_unique<mdns::Advertiser>(mdns_options());
        advertiser->start();
    }

    const bool admin_ok = admin.start();
    if (!admin_ok) {
        log::error("admin_socket_failed");
        if (cfg.host_type == "app") {
            // No usable control channel: never announce readiness or leave a server running.
            platform::request_stop();
        }
    }
    const bool ready_to_serve = !platform::stop_requested();
    if (ready_to_serve && lock_taken) run_status.begin(cfg.config_dir);
    if (ready_to_serve) log::info("core_ready", {{"core_id", core.core_id.substr(0, 16)}});
    if (ready_to_serve && cfg.host_type == "app") {
        nlohmann::json ready = {{"ready", true}, {"endpoint", platform::admin_endpoint(cfg.config_dir)},
                                {"port", cfg.port}, {"serving", cfg.serve_enabled}};
        std::string line = ready.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::fflush(stdout);
    }

    int64_t next_disk = 0, next_backup = mono_ms() + 10 * 60 * 1000, next_ckpt = mono_ms() + 3600 * 1000;
    // Is library.db sound? Looked at as soon as a statement or a backup met damage, and after an edit of a playlist, at most
    // every 10 minutes: what was said to be saved must still be there after the next start. Without an edit nothing is
    // read, so an idle disk is left alone.
    int64_t edits_seen = 0, looked = INT64_MIN / 2;
    int64_t next_tick = 0;
    auto stop_check = platform::stop_requested;
    while (!platform::stop_requested()) {
        int64_t now = mono_ms();
        if (core.server && now >= next_tick && core.server->needs_fast_tick()) {   // C-04: add-window expiry, health events while somebody listens
            core.server->tick();
            if (core.server->event_wanted("health")) core.server->publish_event("health", admin_rpc.health_event());
            next_tick = now + 1000;
        }
        const int64_t edits = core.library->edits();
        if (core.lib_db.wants_look() ? now - looked >= 60000 : edits != edits_seen && now - looked >= 10 * 60000) {
            core.lib_db.look(cfg.library_db(), stop_check);
            edits_seen = edits;
            looked = mono_ms();
        }
        if (now >= next_disk) { disk_guard(core); next_disk = now + 30000; }
        if (now >= next_backup && !core.scanner->scanning() && !core.health.disk_warning) {
            {
                std::lock_guard<std::mutex> g(core.lib_mu);
                backup_library_db(core.lib_db, cfg.backup_dir(), "periodic");
            }
            AdminRpc::snapshot_config(core.auth, cfg.settings_json(), cfg.backup_dir());   // C-03: auth.db + settings.json, keep 7
            next_backup = now + 24LL * 3600 * 1000;
        }
        if (now >= next_ckpt) {
            std::lock_guard<std::mutex> g(core.lib_mu);
            core.lib_db.exec("PRAGMA wal_checkpoint(PASSIVE)");
            next_ckpt = now + 3600 * 1000;
        }
        // Sleep until stop or the next due task: 1 s with a server that has time-sensitive work
        // (pairing/claim window, pending approvals, health subscriber), otherwise at most 5 s for a new DB
        // error or playlist edit. window/approval/subscribe changes call platform::wake_wait().
        const int64_t after = mono_ms();
        const bool fast = core.server && core.server->needs_fast_tick();
        const int64_t cap = fast ? 1000 : 5000;
        int64_t next_due = std::min(next_disk, next_ckpt);
        if (next_backup > after) next_due = std::min(next_due, next_backup);
        if (fast && next_tick > after) next_due = std::min(next_due, next_tick);
        int64_t wait_ms = std::min(after + cap, next_due) - after;
        if (wait_ms < 0) wait_ms = 0;
        if (platform::wait_for_stop(int(wait_ms))) break;
    }
    log::info("core_stopping");
    core.scanner->request_stop();   // a session can be waiting on the same worker for artwork
    { std::lock_guard<std::mutex> g(mdns_mu); if (advertiser) advertiser->stop(); }   // C-06: withdraw while the listener is still up
    admin.stop();
    bool clean = !core.server || core.server->stop();
    roots.stop();   // C-02: after the sessions that may call it are gone
    core.scanner->stop();
    if (!clean) {
        // A connection thread is still running and may touch Core. Make the
        // database durable, then leave without running any destructor.
        {
            std::lock_guard<std::mutex> g(core.lib_mu);
            core.lib_db.exec("PRAGMA wal_checkpoint(TRUNCATE)");
        }
        log::warn("core_stopped_forced");
        run_status.finish(true);   // _exit skips all destructors
        ::_exit(!admin_ok && cfg.host_type == "app" ? 4 : 0);
    }
    {
        std::lock_guard<std::mutex> g(core.lib_mu);
        core.lib_db.exec("PRAGMA wal_checkpoint(TRUNCATE)");
    }
    core.lib_db.close();
    if (core.identity) pkey_free(core.identity);
    log::info("core_stopped");
    run_status.finish(false);
    (void)argc; (void)argv;
    return !admin_ok && cfg.host_type == "app" ? 4 : 0;
}

int main(int argc, char** argv) {
#ifdef _WIN32
    // Until a trusted parent supplies a complete approval, only ordinary startup is exposed.
    // Dispatch must precede signal installation, winsock, mkdirs, logging and database recovery.
    return fidenne::daemon::dispatch_startup(fidenne::daemon::StartupMode::Ordinary, nullptr,
        [&] { return run_ordinary(argc, argv); }, {});
#else
    return run_ordinary(argc, argv);
#endif
}
