// SPDX-License-Identifier: Apache-2.0
#include "config.hpp"
#include "platform/fspath.hpp"
#include <cstdlib>
#include <cstring>

namespace fidenne {

static const char* env(const char* k) { const char* v = std::getenv(k); return (v && *v) ? v : nullptr; }

static int env_int(const char* k, int def, int lo, int hi, std::vector<std::string>* w) {
    const char* v = env(k);
    if (!v) return def;
    char* end = nullptr;
    long x = std::strtol(v, &end, 10);
    if (!end || *end || x < lo || x > hi) {
        if (w) w->push_back(std::string("invalid_") + k);
        return def;
    }
    return int(x);
}

static bool env_bool(const char* k, bool def) {
    const char* v = env(k);
    if (!v) return def;
    return !std::strcmp(v, "true") || !std::strcmp(v, "1") || !std::strcmp(v, "yes");
}

// FIDENNE_PARENT_PID: pure decimal digits in 1..4294967295; otherwise warning and 0.
static int64_t env_parent_pid(const char* k, std::vector<std::string>* w) {
    const char* v = env(k);
    if (!v) return 0;
    uint64_t x = 0;
    bool ok = true;
    for (const char* p = v; *p; ++p) {
        if (*p < '0' || *p > '9') { ok = false; break; }
        x = x * 10 + uint64_t(*p - '0');
        if (x > 4294967295ULL) { ok = false; break; }
    }
    if (!ok || x == 0) {
        if (w) w->push_back(std::string("invalid_") + k);
        return 0;
    }
    return int64_t(x);
}

Config Config::from_env(std::vector<std::string>* w) {
    Config c;
#ifdef _WIN32
    auto path_env = [](const wchar_t* key) {
        const auto* value = _wgetenv(key);
        return value ? platform::narrow(value).value_or("") : std::string();
    };
    c.config_dir = path_env(L"FIDENNE_CONFIG_DIR");
    if (c.config_dir.empty()) {
        auto base = path_env(L"LOCALAPPDATA");
        if (!base.empty()) c.config_dir = base + "/Fidenne/core";
    }
    if (auto s = path_env(L"FIDENNE_MUSIC_ROOTS"); !s.empty()) {
        c.music_roots.clear();
#else
    if (const char* v = env("FIDENNE_CONFIG_DIR")) c.config_dir = v;
    if (const char* v = env("FIDENNE_MUSIC_ROOTS")) {
        c.music_roots.clear();
        std::string s(v);
#endif
        size_t i = 0;
        while (i <= s.size()) {
#ifdef _WIN32
            size_t j = s.find(';', i);
#else
            size_t j = s.find(':', i);
#endif
            if (j == std::string::npos) j = s.size();
            if (j > i) c.music_roots.push_back(s.substr(i, j - i));
            i = j + 1;
        }
        if (!c.music_roots.empty()) c.env_locked.push_back("music_roots");
    }
    if (env("FIDENNE_SERVE_ENABLED")) c.env_locked.push_back("serve_enabled");
    c.serve_enabled = env_bool("FIDENNE_SERVE_ENABLED", false);
    if (const char* v = env("FIDENNE_BIND_MODE")) {
        if (!std::strcmp(v, "lan_only")) { c.bind_mode = BindMode::LanOnly; c.env_locked.push_back("bind_mode"); }
        else if (!std::strcmp(v, "lan_and_tailscale")) { c.bind_mode = BindMode::LanAndTailscale; c.env_locked.push_back("bind_mode"); }
        else if (w) w->push_back("invalid_FIDENNE_BIND_MODE");  // never falls back to a wildcard
    }
    {
        std::vector<std::string> pw;   // own warning list: only a valid FIDENNE_PORT locks the port
        c.port = env_int("FIDENNE_PORT", c.port, 1024, 65535, &pw);
        if (env("FIDENNE_PORT") && pw.empty()) c.env_locked.push_back("port");
        if (w) w->insert(w->end(), pw.begin(), pw.end());
    }
    // A valid value locks the setting (admin.settings reports locked:true and refuses a change).
    auto locked_int = [&](const char* k, const char* name, int def, int lo, int hi) {
        std::vector<std::string> iw;
        int v = env_int(k, def, lo, hi, &iw);
        if (env(k) && iw.empty()) c.env_locked.push_back(name);
        if (w) w->insert(w->end(), iw.begin(), iw.end());
        return v;
    };
    c.max_streams = locked_int("FIDENNE_MAX_STREAMS", "max_streams", c.max_streams, 1, 16);
    // App host tunable only: not a settings key (headless hosts keep the default 0 = unlimited).
    c.max_stream_devices = env_int("FIDENNE_MAX_STREAM_DEVICES", c.max_stream_devices, 0, 16, w);
    c.max_transcodes = locked_int("FIDENNE_MAX_TRANSCODES", "max_transcodes", c.max_transcodes, 1, 8);
    c.max_control_sessions = env_int("FIDENNE_MAX_CONTROL_SESSIONS", c.max_control_sessions, 1, 32, w);
    c.art_cache_mb = locked_int("FIDENNE_ART_CACHE_MB", "art_cache_mb", c.art_cache_mb, 16, 65536);
    c.iface_poll_sec = env_int("FIDENNE_IFACE_POLL_SEC", c.iface_poll_sec, 1, 60, w);
    c.rescan_interval_min = locked_int("FIDENNE_RESCAN_INTERVAL_MIN", "rescan_interval_min", c.rescan_interval_min, 0, 10080);
    c.root_probe_sec = env_int("FIDENNE_ROOT_PROBE_SEC", c.root_probe_sec, 5, 3600, w);
    // FIDENNE_MDNS_ENABLED wins over the legacy FIDENNE_BONJOUR_ENABLED name.
    const char* mdns_key = env("FIDENNE_MDNS_ENABLED") ? "FIDENNE_MDNS_ENABLED" : "FIDENNE_BONJOUR_ENABLED";
    if (env(mdns_key)) c.env_locked.push_back("mdns_enabled");
    c.mdns_enabled = c.bonjour_enabled = env_bool(mdns_key, false);
    if (env("FIDENNE_STATUS_PAGE_ENABLED")) c.env_locked.push_back("status_page_enabled");
    c.status_page_enabled = env_bool("FIDENNE_STATUS_PAGE_ENABLED", false);
    if (const char* v = env("FIDENNE_HOST_TYPE")) {
        if (!std::strcmp(v, "app")) c.host_type = "app";
        c.docker = !std::strcmp(v, "docker");
    }
    c.parent_pid = env_parent_pid("FIDENNE_PARENT_PID", w);
    c.log_stderr = env_bool("FIDENNE_LOG_STDERR", true);
    return c;
}

} // namespace fidenne
