// SPDX-License-Identifier: GPL-3.0-only
// Persisted Core settings (settings.json) layered under environment overrides.
//
// Precedence per setting: environment variable (locked) > settings.json > default.
// Defaults depend on the host type: headless installs serve, advertise over mDNS
// and answer the status page out of the box (installing is the consent to serve);
// "app" hosts (the desktop app acting as a Core) keep everything off until the
// user switches it on.
//
// settings.json holds only what the user chose, so a default that changes per host
// type or release is never frozen into the file. Unknown keys are ignored.
// A file that does not parse is renamed to settings.json.bad (an older .bad gets a time in its name) and defaults apply,
// except that the bind mode fails closed: after a corrupt file or an invalid
// bind_mode value the Core binds lan_only until the user chooses again (serve,
// mDNS and status page keep the headless defaults so a NAS stays reachable and
// can be fixed from the app). The fallback is not written by load(), but any later
// save writes "bind_mode":"lan_only" while it is active, so a restart keeps it.
#pragma once
#include "common/config.hpp"
#include "library/root_store.hpp"

#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace fidenne {

#ifdef _WIN32
namespace platform { class InstanceLock; }
#endif

// Integer-valued keys. The Core name is a string and kept beside them (EffectiveSettings::name).
// MaxStreams..ArtCacheMb are the admin.settings keys of PROTOCOL.md §5.3 (C-03).
enum class SettingKey { ServeEnabled = 0, BindMode, Port, MdnsEnabled, StatusPageEnabled,
                        MaxStreams, MaxTranscodes, RescanIntervalMin, ArtCacheMb, Count };
constexpr int kSettingCount = int(SettingKey::Count);

// Stable name used in settings.json, Config::env_locked and admin/status output.
const char* setting_name(SettingKey k);

struct EffectiveSettings {
    bool serve_enabled = false;
    BindMode bind_mode = BindMode::LanAndTailscale;
    int port = 19420;
    bool mdns_enabled = false;          // read by C-06
    bool status_page_enabled = false;   // read by C-07
    int max_streams = 4;                // 1..16
    int max_transcodes = 2;             // 1..8
    int rescan_interval_min = 360;      // 0 (off) or 5..10080
    int art_cache_mb = 512;             // 16..4096
    std::string name = "FIDENNE Core";  // core_name (PROTOCOL.md §5.2); no env variable, never locked
    bool locked[kSettingCount] = {};    // true: an env var decides; the file cannot change it
    bool is_locked(SettingKey k) const { return locked[int(k)]; }
};

enum class SetResult { Ok, Locked, Invalid, WriteFailed };

struct SettingsLoadReport {
    bool file_found = false;
    bool unreadable = false;    // there, but it cannot be read (permission, disk): not touched, the Core must not start
    bool corrupt = false;       // unparseable or not a JSON object; renamed to .bad
    bool bad_kept = false;      // the .bad copy exists now
    std::vector<std::string> warnings;   // settings_corrupt, settings_invalid_<key>, settings_fallback_<key>, ...
};

class SettingsStore : public RootsStore {
public:
    // `env_cfg` is the result of Config::from_env: its values for keys listed in
    // env_locked are the overrides, host_type selects the defaults.
    SettingsStore(const std::string& path, const Config& env_cfg);

    SettingsLoadReport load();                       // call once at start

#ifdef _WIN32
    // Existing managed profile only. All three expectations must come from prior local approval.
    // A failure is terminal for this startup. Do not fall back to load().
    bool load_existing(platform::InstanceLock& lock, const std::string& approved_sha256,
                       const EffectiveSettings& approved, const std::vector<std::string>& approved_roots);
#endif

    // Small read API (thread-safe snapshots).
    EffectiveSettings effective() const;
    bool serve_enabled() const { return effective().serve_enabled; }
    bool mdns_enabled() const { return effective().mdns_enabled; }
    bool status_page_enabled() const { return effective().status_page_enabled; }

    // Writers persist atomically before returning Ok. Locked keys are refused.
    SetResult set_bool(SettingKey k, bool v);
    SetResult set_bind_mode(BindMode m);
    SetResult set_port(int port);
    SetResult set_int(SettingKey k, int v);          // MaxStreams..ArtCacheMb
    SetResult set_name(const std::string& name);     // caller validates the core_name format
    // All-or-nothing update with one write: Locked if any key is locked, Invalid if any
    // value is out of range; nothing changes unless the result is Ok.
    SetResult set_many(const std::vector<std::pair<SettingKey, int>>& values, const std::optional<std::string>& name);
    SetResult reset(SettingKey k);                   // back to the default

    // Copy the effective values into a Config (serve, bind, port, mdns, status page, limits).
    void apply(Config& cfg) const;

    static EffectiveSettings defaults_for(const std::string& host_type);

    // ---- music roots (C-02): the RootsStore the roots service persists through ----
    // settings.json keys: "music_roots": [{"path","origin":"user"|"auto"}] (plain strings are read
    // as user roots), "music_roots_dismissed": [path]. At most kMaxRoots / kMaxDismissed absolute
    // paths; anything else is ignored with the warning settings_invalid_music_roots. A save writes
    // the same atomic 0600 file as the other settings. Not part of SettingKey: the list has no
    // single value, and its lock (FIDENNE_MUSIC_ROOTS) covers the whole list.
    bool roots_locked() const override;
    std::vector<std::string> env_roots() const override;
    RootsState load_roots() const override;
    bool save_roots(const RootsState& s) override;

private:
    SetResult set_value(SettingKey k, int v);
    bool save_locked() const;
    EffectiveSettings effective_locked() const;

    mutable std::mutex mu_;
    std::string path_;
    EffectiveSettings defaults_;
    std::optional<int> env_[kSettingCount];        // locked values
    std::optional<int> persisted_[kSettingCount];  // user choices from the file
    std::optional<std::string> name_;              // user choice for the Core name
    bool bind_fallback_ = false;                   // corrupt/invalid file: bind lan_only until an explicit choice
#ifdef _WIN32
    bool existing_app_ = false;
#endif
    bool roots_locked_ = false;
    std::vector<std::string> env_roots_;
    RootsState roots_;                             // persisted roots (unused while locked)
};

} // namespace fidenne
