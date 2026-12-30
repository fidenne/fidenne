// SPDX-License-Identifier: Apache-2.0
// Runtime configuration from environment variables (FR-REL-07: unknown keys are
// ignored and every key has a default, so old setups keep working).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace fidenne {

enum class BindMode { LanAndTailscale, LanOnly };

struct Config {
    std::string config_dir = "/config";
    // FIDENNE_MUSIC_ROOTS (":"-separated). Empty unless the variable is set: then it is also listed in
    // env_locked as "music_roots" and folder management is locked. Otherwise the roots come from
    // settings.json / auto-detection (library/roots.hpp).
    std::vector<std::string> music_roots;
    bool serve_enabled = false;
    BindMode bind_mode = BindMode::LanAndTailscale;
    int port = 19420;                 // [proposal] see docs/IMPLEMENTATION_PLAN.md 2.3
    int max_streams = 4;              // 1..16
    int max_stream_devices = 0;       // 0 = unlimited; 0..16 (app host: devices streaming at once)
    int max_transcodes = 2;           // 1..8
    int max_control_sessions = 8;     // 1..32
    int art_cache_mb = 512;
    int iface_poll_sec = 5;           // [proposal] 2.2
    int rescan_interval_min = 360;    // periodic incremental rescan
    int root_probe_sec = 30;          // offline root re-check
    bool bonjour_enabled = false;     // legacy alias of mdns_enabled (kept in sync by SettingsStore::apply)
    bool mdns_enabled = false;        // DNS-SD advertise (C-06); the real default comes from SettingsStore
    bool status_page_enabled = false; // LAN status page (C-07); likewise
    std::string host_type = "headless";
    bool docker = false;   // deployment detail; host_type on the wire remains headless
    int64_t parent_pid = 0;           // FIDENNE_PARENT_PID: stop when this process ends
    // Setting names (see core/settings.hpp) whose environment variable was set
    // to a valid value. Those are "locked": the settings file cannot change them.
    std::vector<std::string> env_locked;
    bool log_stderr = true;

    std::string auth_db() const { return config_dir + "/auth.db"; }
    std::string library_db() const { return config_dir + "/library.db"; }
    std::string art_dir() const { return config_dir + "/art_cache"; }
    std::string log_dir() const { return config_dir + "/logs"; }
    std::string run_dir() const { return config_dir + "/run"; }
    std::string backup_dir() const { return config_dir + "/backups"; }
    std::string diag_dir() const { return config_dir + "/diag"; }
    std::string settings_json() const { return config_dir + "/settings.json"; }
    std::string admin_socket() const { return run_dir() + "/admin.sock"; }

    static Config from_env(std::vector<std::string>* warnings);
};

} // namespace fidenne
