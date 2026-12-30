// SPDX-License-Identifier: GPL-3.0-only
#include "core/settings.hpp"
#include "common/log.hpp"
#include "common/util.hpp"
#include "json.hpp"
#ifdef _WIN32
#include "core/admin_rpc.hpp"
#include <set>
#endif

#include <cstdio>
#include "platform/fspath.hpp"   // C-08: exists / rename_replace (POSIX: access / rename as before)

namespace fidenne {

using json = nlohmann::json;

namespace {

constexpr size_t kMaxSettingsBytes = 64 * 1024;
constexpr int kPortMin = 1024, kPortMax = 65535;

constexpr const char* kNames[kSettingCount] = {"serve_enabled", "bind_mode", "port", "mdns_enabled", "status_page_enabled",
                                               "max_streams", "max_transcodes", "rescan_interval_min", "art_cache_mb"};
constexpr const char* kNameKey = "name";
constexpr size_t kNameMaxBytes = 63;   // DNS-SD instance name limit (core_name)

// Before settings.json.bad is written: an older one with other content stays, under a name with a time.
bool free_bad(const std::string& bad, const std::vector<uint8_t>* next) {
    if (!platform::exists(bad)) return true;
    auto old = read_file_bounded(bad, kMaxSettingsBytes);
    if (old && next && *old == *next) return true;
    int64_t t = now_unix_ms();
    while (platform::exists(bad + "-" + std::to_string(t))) ++t;
    return platform::rename_replace(bad, bad + "-" + std::to_string(t));
}

bool is_bool_key(SettingKey k) { return k == SettingKey::ServeEnabled || k == SettingKey::MdnsEnabled || k == SettingKey::StatusPageEnabled; }

bool valid_value(SettingKey k, int v) {
    switch (k) {
        case SettingKey::Port: return v >= kPortMin && v <= kPortMax;
        case SettingKey::MaxStreams: return v >= 1 && v <= 16;
        case SettingKey::MaxTranscodes: return v >= 1 && v <= 8;
        case SettingKey::RescanIntervalMin: return v == 0 || (v >= 5 && v <= 10080);
        case SettingKey::ArtCacheMb: return v >= 16 && v <= 4096;
        default: return v == 0 || v == 1;   // bool, or bind mode (1 = lan_only)
    }
}

bool is_int_key(SettingKey k) {
    return k == SettingKey::Port || k == SettingKey::MaxStreams || k == SettingKey::MaxTranscodes ||
           k == SettingKey::RescanIntervalMin || k == SettingKey::ArtCacheMb;
}

// Load-time sanity for the stored name; the strict core_name check runs where it is set.
bool plausible_name(const std::string& s) { return !s.empty() && s.size() <= kNameMaxBytes && utf8_valid(s); }

int env_value(SettingKey k, const Config& c) {
    switch (k) {
        case SettingKey::ServeEnabled: return c.serve_enabled;
        case SettingKey::BindMode: return c.bind_mode == BindMode::LanOnly;
        case SettingKey::Port: return c.port;
        case SettingKey::MdnsEnabled: return c.mdns_enabled;
        case SettingKey::StatusPageEnabled: return c.status_page_enabled;
        case SettingKey::MaxStreams: return c.max_streams;
        case SettingKey::MaxTranscodes: return c.max_transcodes;
        case SettingKey::RescanIntervalMin: return c.rescan_interval_min;
        case SettingKey::ArtCacheMb: return c.art_cache_mb;
        default: return 0;
    }
}

void put(EffectiveSettings& e, SettingKey k, int v) {
    switch (k) {
        case SettingKey::ServeEnabled: e.serve_enabled = v != 0; break;
        case SettingKey::BindMode: e.bind_mode = v ? BindMode::LanOnly : BindMode::LanAndTailscale; break;
        case SettingKey::Port: e.port = v; break;
        case SettingKey::MdnsEnabled: e.mdns_enabled = v != 0; break;
        case SettingKey::StatusPageEnabled: e.status_page_enabled = v != 0; break;
        case SettingKey::MaxStreams: e.max_streams = v; break;
        case SettingKey::MaxTranscodes: e.max_transcodes = v; break;
        case SettingKey::RescanIntervalMin: e.rescan_interval_min = v; break;
        case SettingKey::ArtCacheMb: e.art_cache_mb = v; break;
        default: break;
    }
}

} // namespace

const char* setting_name(SettingKey k) { return int(k) >= 0 && int(k) < kSettingCount ? kNames[int(k)] : ""; }

EffectiveSettings SettingsStore::defaults_for(const std::string& host_type) {
    EffectiveSettings d;
    bool headless = host_type != "app";   // installing a headless Core is the consent to serve (Q1/Q2)
    d.serve_enabled = headless;
    d.mdns_enabled = headless;
    d.status_page_enabled = headless;
    d.bind_mode = BindMode::LanAndTailscale;
    d.port = Config{}.port;
    // words.json "settings" defaults (contract v1.1).
    d.max_streams = headless ? 4 : 2;
    d.max_transcodes = headless ? 2 : 1;
    d.rescan_interval_min = 360;
    d.art_cache_mb = 512;
    d.name = "FIDENNE Core";
    return d;
}

SettingsStore::SettingsStore(const std::string& path, const Config& env_cfg)
    : path_(path), defaults_(defaults_for(env_cfg.host_type)) {
#ifdef _WIN32
    existing_app_ = env_cfg.host_type == "app" && path == env_cfg.settings_json() &&
                    env_cfg.max_stream_devices == 2;
#endif
    for (const auto& name : env_cfg.env_locked)
        for (int i = 0; i < kSettingCount; ++i)
            if (name == kNames[i]) env_[i] = env_value(SettingKey(i), env_cfg);
    for (const auto& name : env_cfg.env_locked)
        if (name == "music_roots") { roots_locked_ = true; env_roots_ = env_cfg.music_roots; }
}

#ifdef _WIN32
bool SettingsStore::load_existing(platform::InstanceLock& lock, const std::string& approved_sha256,
                                  const EffectiveSettings& approved, const std::vector<std::string>& approved_roots) {
    std::lock_guard<std::mutex> g(mu_);
    if (!existing_app_ || !roots_locked_ || approved_roots.empty() || approved_roots.size() > size_t(kMaxRoots) ||
        approved_roots != env_roots_ || approved_sha256.size() != 64) return false;

    // The approved snapshot must itself satisfy the managed Windows host contract.
    for (auto key : {SettingKey::ServeEnabled, SettingKey::Port, SettingKey::BindMode, SettingKey::MdnsEnabled,
                     SettingKey::StatusPageEnabled, SettingKey::MaxStreams, SettingKey::MaxTranscodes})
        if (!approved.is_locked(key)) return false;
    if (!approved.serve_enabled || approved.port != 19420 || !approved.mdns_enabled || approved.status_page_enabled ||
        approved.max_streams != 4 || approved.max_transcodes != 1) return false;

    auto valid_path = [](const std::string& p) {
        return storable_root_path(p) && !platform::pathstr_detail::has_dot_component(p, true);
    };
    std::set<std::string> seen;
    for (const auto& path : approved_roots)
        if (!valid_path(path) || !seen.insert(platform::pathstr_detail::win_key(path)).second) return false;

    auto bytes = lock.read_existing_settings(path_, kMaxSettingsBytes);
    if (!bytes || to_hex(sha256(bytes->data(), bytes->size())) != approved_sha256) return false;
    // Only accept the existing writer's JSON representation. A second spelling, duplicate
    // keys, a trailing NUL or extra data cannot round-trip to these exact bytes.
    const std::string data(bytes->begin(), bytes->end());
    bool too_deep = false;
    auto bounded = [&](int depth, json::parse_event_t, json&) {
        if (depth > 4) too_deep = true;
        return !too_deep;
    };
    auto j = json::parse(data, bounded, false);
    if (too_deep || !j.is_object() || !j.contains("version") || !j["version"].is_number_integer() ||
        j["version"] != 1 || j.dump(2) + "\n" != data) return false;
    j.erase("version");

    // save_locked() omits unchosen values. Accept those only when their effective
    // app values AND environment-lock flags exactly match the prior approval.
    std::optional<int> values[kSettingCount];
    EffectiveSettings e = defaults_;
    for (int i = 0; i < kSettingCount; ++i) {
        const auto key = SettingKey(i);
        auto it = j.find(kNames[i]);
        if (it != j.end()) {
            if (is_bool_key(key) && it->is_boolean()) values[i] = it->get<bool>() ? 1 : 0;
            else if (key == SettingKey::BindMode && (*it == "lan_only" || *it == "lan_and_tailscale"))
                values[i] = *it == "lan_only" ? 1 : 0;
            else if (is_int_key(key) && it->is_number_unsigned() && it->get<uint64_t>() <= uint64_t(kPortMax))
                values[i] = it->get<int>();
            if (!values[i] || !valid_value(key, *values[i])) return false;
            j.erase(it);
        }
        if (env_[i]) {
            if (!valid_value(key, *env_[i])) return false;
            e.locked[i] = true;
            put(e, key, *env_[i]);
        } else if (values[i]) put(e, key, *values[i]);
        if (e.locked[i] != approved.locked[i]) return false;
    }
    std::optional<std::string> name;
    if (j.contains(kNameKey)) {
        if (!j[kNameKey].is_string()) return false;
        name = j[kNameKey].get<std::string>();
        if (!AdminRpc::valid_core_name(*name)) return false;
        e.name = *name;
        j.erase(kNameKey);
    }
    if (e.name != approved.name || e.serve_enabled != approved.serve_enabled || e.port != approved.port ||
        e.bind_mode != approved.bind_mode || e.mdns_enabled != approved.mdns_enabled ||
        e.status_page_enabled != approved.status_page_enabled || e.max_streams != approved.max_streams ||
        e.max_transcodes != approved.max_transcodes || e.art_cache_mb != approved.art_cache_mb ||
        e.rescan_interval_min != approved.rescan_interval_min) return false;

    RootsState roots;
    if (j.contains("music_roots")) {
        const auto& list = j["music_roots"];
        if (!list.is_array() || list.size() > size_t(kMaxRoots)) return false;
        seen.clear();
        roots.configured = true;
        for (const auto& item : list) {
            if (!item.is_object() || item.size() != 2 || !item.contains("path") || !item["path"].is_string() ||
                !item.contains("origin") || (item["origin"] != "user" && item["origin"] != "auto")) return false;
            auto path = item["path"].get<std::string>();
            if (!valid_path(path) || !seen.insert(platform::pathstr_detail::win_key(path)).second) return false;
            roots.roots.push_back({path, item["origin"].get<std::string>()});
        }
        j.erase("music_roots");
    }
    if (j.contains("music_roots_dismissed")) {
        const auto& list = j["music_roots_dismissed"];
        if (!list.is_array() || list.size() > size_t(kMaxDismissed)) return false;
        seen.clear();
        for (const auto& item : list) {
            if (!item.is_string()) return false;
            auto path = item.get<std::string>();
            if (!valid_path(path) || !seen.insert(platform::pathstr_detail::win_key(path)).second) return false;
            roots.dismissed.push_back(path);
        }
        j.erase("music_roots_dismissed");
    }
    if (!j.empty()) return false;
    for (int i = 0; i < kSettingCount; ++i) persisted_[i] = values[i];
    name_ = std::move(name);
    roots_ = std::move(roots);
    bind_fallback_ = false;
    return true;
}
#endif

SettingsLoadReport SettingsStore::load() {
    std::lock_guard<std::mutex> g(mu_);
    SettingsLoadReport rep;
    for (auto& p : persisted_) p.reset();
    roots_ = RootsState{};
    name_.reset();
    bind_fallback_ = false;
    if (!platform::exists(path_)) return rep;   // first run: defaults
    rep.file_found = true;

    json j;
    auto data = read_file_bounded(path_, kMaxSettingsBytes);
    if (!data) {
        auto i = platform::stat_path(path_, true);
        if (i && i->is_regular && i->size <= kMaxSettingsBytes) { rep.unreadable = true; return rep; }
    }
    if (data) j = json::parse(data->begin(), data->end(), nullptr, false);
    else j = json::value_t::discarded;
    if (j.is_discarded() || !j.is_object()) {
        // Keep the unreadable file for the owner to inspect, then run on defaults.
        rep.corrupt = true;
        rep.warnings.push_back("settings_corrupt");
        bind_fallback_ = true;   // the old bind choice is unknown: never widen
        rep.warnings.push_back("settings_fallback_bind_mode");
        std::string bad = path_ + ".bad";
        rep.bad_kept = free_bad(bad, data ? &*data : nullptr) && platform::rename_replace(path_, bad);
        if (!rep.bad_kept) rep.warnings.push_back("settings_bad_copy_failed");
        return rep;
    }
    // Music roots (C-02). The key being there means the user (or an earlier run) chose: first-run auto-detection
    // never runs and never rewrites it. Valid entries are kept; an invalid entry, a surplus entry or a value that is
    // not a list is dropped with a warning, and the file is first copied to settings.json.bad so nothing is lost.
    {
        auto it = j.find("music_roots");
        if (it != j.end()) {
            bool bad = !it->is_array();
            RootsState rs;
            rs.configured = true;
            if (it->is_array()) {
                for (const auto& e : *it) {
                    RootRecord r;
                    r.origin = "user";
                    bool entry_ok = true;
                    if (e.is_string()) r.path = e.get<std::string>();
                    else if (e.is_object() && e.contains("path") && e["path"].is_string()) {
                        r.path = e["path"].get<std::string>();
                        if (e.contains("origin") && e["origin"].is_string() && e["origin"].get<std::string>() == "auto") r.origin = "auto";
                    } else entry_ok = false;
                    if (entry_ok && !storable_root_path(r.path)) entry_ok = false;
                    if (!entry_ok) { bad = true; continue; }
                    bool dup = false;
                    for (const auto& x : rs.roots) dup = dup || x.path == r.path;
                    if (dup) continue;
                    if (rs.roots.size() >= size_t(kMaxRoots)) { bad = true; continue; }
                    rs.roots.push_back(std::move(r));
                }
            }
            roots_ = std::move(rs);
            if (bad) {
                rep.warnings.push_back("settings_invalid_music_roots");
                if (free_bad(path_ + ".bad", &*data)) write_file_atomic(path_ + ".bad", data->data(), data->size(), 0600);   // best effort
            }
        }
        auto dt = j.find("music_roots_dismissed");
        if (dt != j.end()) {
            if (dt->is_array() && dt->size() <= size_t(kMaxDismissed)) {
                for (const auto& e : *dt)
                    if (e.is_string() && storable_root_path(e.get<std::string>())) roots_.dismissed.push_back(e.get<std::string>());
            } else rep.warnings.push_back("settings_invalid_music_roots_dismissed");
        }
    }
    for (int i = 0; i < kSettingCount; ++i) {
        SettingKey k = SettingKey(i);
        auto it = j.find(kNames[i]);
        if (it == j.end()) continue;
        int v = -1;
        if (is_bool_key(k)) { if (it->is_boolean()) v = it->get<bool>() ? 1 : 0; }
        else if (k == SettingKey::BindMode) {
            if (it->is_string()) {
                std::string s = it->get<std::string>();
                if (s == "lan_only") v = 1; else if (s == "lan_and_tailscale") v = 0;
            }
        } else if (is_int_key(k) && it->is_number_integer()) {
            int64_t x = it->get<int64_t>();
            if (x >= 0 && x <= kPortMax && valid_value(k, int(x))) v = int(x);
        }
        if (v < 0) {
            // Key ignored. Serve/mDNS/status/port take the default; the bind mode fails closed to lan_only.
            rep.warnings.push_back(std::string("settings_invalid_") + kNames[i]);
            if (k == SettingKey::BindMode) { bind_fallback_ = true; rep.warnings.push_back("settings_fallback_bind_mode"); }
            continue;
        }
        persisted_[i] = v;
    }
    auto nit = j.find(kNameKey);
    if (nit != j.end()) {
        if (nit->is_string() && plausible_name(nit->get<std::string>())) name_ = nit->get<std::string>();
        else rep.warnings.push_back("settings_invalid_name");
    }
    return rep;
}

EffectiveSettings SettingsStore::effective_locked() const {
    EffectiveSettings e = defaults_;
    for (int i = 0; i < kSettingCount; ++i) {
        SettingKey k = SettingKey(i);
        if (env_[i]) { put(e, k, *env_[i]); e.locked[i] = true; }
        else if (persisted_[i]) put(e, k, *persisted_[i]);
        else if (k == SettingKey::BindMode && bind_fallback_) put(e, k, 1);   // lan_only
    }
    if (name_) e.name = *name_;
    return e;
}

EffectiveSettings SettingsStore::effective() const {
    std::lock_guard<std::mutex> g(mu_);
    return effective_locked();
}

bool SettingsStore::save_locked() const {
    json j = {{"version", 1}};
    for (int i = 0; i < kSettingCount; ++i) {
        if (!persisted_[i]) continue;
        SettingKey k = SettingKey(i);
        if (is_bool_key(k)) j[kNames[i]] = *persisted_[i] != 0;
        else if (k == SettingKey::BindMode) j[kNames[i]] = *persisted_[i] ? "lan_only" : "lan_and_tailscale";
        else j[kNames[i]] = *persisted_[i];
    }
    if (name_) j[kNameKey] = *name_;
    // An active fail-closed fallback is made durable by any save, so a restart cannot widen the bind.
    if (bind_fallback_ && !persisted_[int(SettingKey::BindMode)]) j[kNames[int(SettingKey::BindMode)]] = "lan_only";
    if (roots_.configured) {
        json arr = json::array();
        for (const auto& r : roots_.roots) arr.push_back({{"path", r.path}, {"origin", r.origin == "auto" ? "auto" : "user"}});
        j["music_roots"] = std::move(arr);
    }
    if (!roots_.dismissed.empty()) j["music_roots_dismissed"] = roots_.dismissed;
    // Every string above was checked where it was set. The strict writer would end the process on one that is not UTF-8.
    std::string s = j.dump(2, ' ', false, json::error_handler_t::replace) + "\n";
    return write_file_atomic(path_, reinterpret_cast<const uint8_t*>(s.data()), s.size(), 0600);
}

SetResult SettingsStore::set_value(SettingKey k, int v) {
    if (int(k) < 0 || int(k) >= kSettingCount || !valid_value(k, v)) return SetResult::Invalid;
    std::lock_guard<std::mutex> g(mu_);
    if (env_[int(k)]) return SetResult::Locked;
    auto old = persisted_[int(k)];
    bool old_fb = bind_fallback_;
    persisted_[int(k)] = v;
    if (k == SettingKey::BindMode) bind_fallback_ = false;   // an explicit choice replaces the fallback
    if (!save_locked()) { persisted_[int(k)] = old; bind_fallback_ = old_fb; return SetResult::WriteFailed; }
    return SetResult::Ok;
}

SetResult SettingsStore::set_bool(SettingKey k, bool v) {
    return is_bool_key(k) ? set_value(k, v ? 1 : 0) : SetResult::Invalid;
}
SetResult SettingsStore::set_int(SettingKey k, int v) {
    return is_int_key(k) && k != SettingKey::Port ? set_value(k, v) : SetResult::Invalid;
}

SetResult SettingsStore::set_name(const std::string& name) { return set_many({}, name); }

SetResult SettingsStore::set_many(const std::vector<std::pair<SettingKey, int>>& values, const std::optional<std::string>& name) {
    for (auto& [k, v] : values)
        if (int(k) < 0 || int(k) >= kSettingCount || !valid_value(k, v)) return SetResult::Invalid;
    if (name && !plausible_name(*name)) return SetResult::Invalid;
    std::lock_guard<std::mutex> g(mu_);
    for (auto& kv : values) if (env_[int(kv.first)]) return SetResult::Locked;
    std::vector<std::optional<int>> old(std::begin(persisted_), std::end(persisted_));
    auto old_name = name_;
    bool old_fb = bind_fallback_;
    for (auto& [k, v] : values) {
        persisted_[int(k)] = v;
        if (k == SettingKey::BindMode) bind_fallback_ = false;   // an explicit choice replaces the fallback
    }
    if (name) name_ = *name;
    if (!save_locked()) {
        for (int i = 0; i < kSettingCount; ++i) persisted_[i] = old[size_t(i)];
        name_ = old_name;
        bind_fallback_ = old_fb;
        return SetResult::WriteFailed;
    }
    return SetResult::Ok;
}

SetResult SettingsStore::set_bind_mode(BindMode m) { return set_value(SettingKey::BindMode, m == BindMode::LanOnly ? 1 : 0); }
SetResult SettingsStore::set_port(int port) { return set_value(SettingKey::Port, port); }

SetResult SettingsStore::reset(SettingKey k) {
    if (int(k) < 0 || int(k) >= kSettingCount) return SetResult::Invalid;
    std::lock_guard<std::mutex> g(mu_);
    if (env_[int(k)]) return SetResult::Locked;
    auto old = persisted_[int(k)];
    persisted_[int(k)].reset();   // reset keeps a bind fallback: only an explicit choice replaces it
    if (!save_locked()) { persisted_[int(k)] = old; return SetResult::WriteFailed; }
    return SetResult::Ok;
}

bool SettingsStore::roots_locked() const { return roots_locked_; }

std::vector<std::string> SettingsStore::env_roots() const { return env_roots_; }

RootsState SettingsStore::load_roots() const {
    std::lock_guard<std::mutex> g(mu_);
    return roots_;
}

bool SettingsStore::save_roots(const RootsState& s) {
    if (roots_locked_) return false;
    if (s.roots.size() > size_t(kMaxRoots) || s.dismissed.size() > size_t(kMaxDismissed)) return false;
    RootsState next;
    next.configured = s.configured;
    for (const auto& r : s.roots) if (storable_root_path(r.path)) next.roots.push_back(r);
    for (const auto& d : s.dismissed) if (storable_root_path(d)) next.dismissed.push_back(d);
    if (next.roots.empty() && !s.roots.empty()) return false;   // nothing of it can be stored: keep what is there
    if (size_t left_out = s.roots.size() - next.roots.size()) log::warn("settings_roots_left_out", {{"count", int64_t(left_out)}});
    std::lock_guard<std::mutex> g(mu_);
    RootsState old = std::move(roots_);
    roots_ = std::move(next);
    if (!save_locked()) { roots_ = std::move(old); return false; }
    return true;
}

void SettingsStore::apply(Config& cfg) const {
    EffectiveSettings e = effective();
    cfg.serve_enabled = e.serve_enabled;
    cfg.bind_mode = e.bind_mode;
    cfg.port = e.port;
    cfg.mdns_enabled = cfg.bonjour_enabled = e.mdns_enabled;
    cfg.status_page_enabled = e.status_page_enabled;
    cfg.max_streams = e.max_streams;
    cfg.max_transcodes = e.max_transcodes;
    cfg.rescan_interval_min = e.rescan_interval_min;
    cfg.art_cache_mb = e.art_cache_mb;
}

} // namespace fidenne
