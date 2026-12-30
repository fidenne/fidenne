// SPDX-License-Identifier: Apache-2.0
// C-01: settings.json store: precedence (default < file < env), locked reporting,
// atomic 0600 writes, corruption handling.
#include "common/config.hpp"
#include "common/util.hpp"
#include "core/settings.hpp"
#include "platform/files.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>
#ifdef _WIN32
static void setenv(const char* key, const char* value, int) { _putenv_s(key, value); }
static void unsetenv(const char* key) { _putenv_s(key, ""); }
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#endif
using namespace fidenne;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static const char* kEnvVars[] = {"FIDENNE_SERVE_ENABLED", "FIDENNE_BIND_MODE", "FIDENNE_PORT", "FIDENNE_MDNS_ENABLED",
                                 "FIDENNE_BONJOUR_ENABLED", "FIDENNE_STATUS_PAGE_ENABLED", "FIDENNE_HOST_TYPE", "FIDENNE_CONFIG_DIR"};
static void clear_env() { for (auto k : kEnvVars) ::unsetenv(k); }

static std::string make_dir() {
#ifdef _WIN32
    auto dir = platform::temp_dir() + "/fid-settings-" + std::to_string(_getpid());
    return !platform::exists(dir) && platform::mkdirs(dir, 0700) ? dir : "";
#else
    char tmpl[] = "/tmp/fid-settings-XXXXXX";
    char* d = ::mkdtemp(tmpl);
    return d ? d : "";
#endif
}
static std::string slurp(const std::string& p) {
    auto b = read_file_bounded(p, 1 << 20);
    return b ? std::string(b->begin(), b->end()) : std::string("<none>");
}
static void spit(const std::string& p, const std::string& s) {
    write_file_atomic(p, reinterpret_cast<const uint8_t*>(s.data()), s.size(), 0600);
}
static bool exists(const std::string& p) { return fileops::access(p.c_str(), F_OK) == 0; }
static Config env_cfg() { std::vector<std::string> w; return Config::from_env(&w); }

static int count_tmp_files(const std::string& dir) {
    int n = 0;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (dirent* e = ::readdir(d)) if (std::string(e->d_name).find(".tmp") != std::string::npos) ++n;
        ::closedir(d);
    }
    return n;
}

int main() {
    clear_env();
    std::string dir = make_dir();
    CHECK(!dir.empty());
    if (dir.empty()) return 1;
    std::string path = dir + "/settings.json";

    // Defaults by host type (Q1/Q2): headless on, app off.
    {
        auto h = SettingsStore::defaults_for("headless");
        CHECK(h.serve_enabled && h.mdns_enabled && h.status_page_enabled);
        auto a = SettingsStore::defaults_for("app");
        CHECK(!a.serve_enabled && !a.mdns_enabled && !a.status_page_enabled);
        CHECK(h.port == 19420 && h.bind_mode == BindMode::LanAndTailscale);
    }

    // No file, no env: headless defaults, nothing locked, nothing written by load().
    {
        SettingsStore s(path, env_cfg());
        auto r = s.load();
        CHECK(!r.file_found && !r.corrupt && r.warnings.empty());
        auto e = s.effective();
        CHECK(e.serve_enabled && e.mdns_enabled && e.status_page_enabled);
        for (int i = 0; i < kSettingCount; ++i) CHECK(!e.locked[i]);
        CHECK(s.mdns_enabled() && s.status_page_enabled() && s.serve_enabled());
        CHECK(!exists(path));
    }

    // App host: everything off by default (FIDENNE_HOST_TYPE=app).
    {
        ::setenv("FIDENNE_HOST_TYPE", "app", 1);
        SettingsStore s(path, env_cfg());
        s.load();
        auto e = s.effective();
        CHECK(!e.serve_enabled && !e.mdns_enabled && !e.status_page_enabled);
        ::unsetenv("FIDENNE_HOST_TYPE");
    }

    // Persist round trip: atomic, 0600, only chosen keys stored, no temp file left.
    {
        SettingsStore s(path, env_cfg());
        s.load();
        CHECK(s.set_bool(SettingKey::MdnsEnabled, false) == SetResult::Ok);
        CHECK(s.set_port(20000) == SetResult::Ok);
        CHECK(s.set_bind_mode(BindMode::LanOnly) == SetResult::Ok);
#ifdef _WIN32
        CHECK(platform::private_to_user(path));
#else
        struct stat st{};
        CHECK(::stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
#endif
        std::string txt = slurp(path);
        CHECK(txt.find("\"mdns_enabled\": false") != std::string::npos);
        CHECK(txt.find("serve_enabled") == std::string::npos);   // untouched keys stay out of the file
        CHECK(!exists(path + ".bad"));

        SettingsStore s2(path, env_cfg());
        auto r = s2.load();
        CHECK(r.file_found && !r.corrupt && r.warnings.empty());
        auto e = s2.effective();
        CHECK(!e.mdns_enabled && e.serve_enabled && e.status_page_enabled);
        CHECK(e.port == 20000 && e.bind_mode == BindMode::LanOnly);

        // apply() copies the effective values into Config.
        Config c = env_cfg();
        s2.apply(c);
        CHECK(!c.mdns_enabled && !c.bonjour_enabled && c.serve_enabled && c.status_page_enabled);
        CHECK(c.port == 20000 && c.bind_mode == BindMode::LanOnly);

        // reset() returns a key to its default and drops it from the file.
        CHECK(s2.reset(SettingKey::MdnsEnabled) == SetResult::Ok);
        CHECK(s2.mdns_enabled());
        CHECK(slurp(path).find("mdns_enabled") == std::string::npos);
        // Invalid values are refused and change nothing.
        CHECK(s2.set_port(80) == SetResult::Invalid);
        CHECK(s2.set_port(70000) == SetResult::Invalid);
        CHECK(s2.set_bool(SettingKey::Port, true) == SetResult::Invalid);
        CHECK(s2.effective().port == 20000);
    }

    // Precedence: env wins over the file and is reported as locked; the file is not changed.
    {
        spit(path, "{\"version\":1,\"serve_enabled\":true,\"mdns_enabled\":false,\"port\":20001}");
        ::setenv("FIDENNE_SERVE_ENABLED", "false", 1);
        ::setenv("FIDENNE_BONJOUR_ENABLED", "1", 1);   // legacy name still locks mdns
        ::setenv("FIDENNE_PORT", "notanumber", 1);     // invalid env: ignored, not locked, file value applies
        std::string before = slurp(path);
        SettingsStore s(path, env_cfg());
        s.load();
        auto e = s.effective();
        CHECK(!e.serve_enabled && e.is_locked(SettingKey::ServeEnabled));
        CHECK(e.mdns_enabled && e.is_locked(SettingKey::MdnsEnabled));
        CHECK(e.port == 20001 && !e.is_locked(SettingKey::Port));
        CHECK(!e.is_locked(SettingKey::StatusPageEnabled) && e.status_page_enabled);
        CHECK(s.set_bool(SettingKey::ServeEnabled, true) == SetResult::Locked);
        CHECK(s.reset(SettingKey::MdnsEnabled) == SetResult::Locked);
        CHECK(!s.serve_enabled());
        CHECK(slurp(path) == before);
        // A locked value never leaks into the file when another key is saved.
        CHECK(s.set_bool(SettingKey::StatusPageEnabled, false) == SetResult::Ok);
        CHECK(slurp(path).find("\"serve_enabled\": true") != std::string::npos);   // the user's old choice, not the env value
        CHECK(slurp(path).find("\"mdns_enabled\": false") != std::string::npos);
        clear_env();

        ::setenv("FIDENNE_MDNS_ENABLED", "false", 1);
        ::setenv("FIDENNE_BONJOUR_ENABLED", "true", 1);   // new name wins
        ::setenv("FIDENNE_PORT", "20002", 1);
        ::setenv("FIDENNE_BIND_MODE", "lan_only", 1);
        SettingsStore s2(path, env_cfg());
        s2.load();
        auto e2 = s2.effective();
        CHECK(!e2.mdns_enabled && e2.is_locked(SettingKey::MdnsEnabled));
        CHECK(e2.port == 20002 && e2.is_locked(SettingKey::Port));
        CHECK(e2.bind_mode == BindMode::LanOnly && e2.is_locked(SettingKey::BindMode));
        CHECK(s2.set_port(20003) == SetResult::Locked);
        clear_env();
    }

    // Corruption: unparseable file kept as .bad, defaults apply, store keeps working.
    {
        spit(path, "{ this is not json");
        std::string garbage = slurp(path);
        fileops::unlink((path + ".bad").c_str());
        SettingsStore s(path, env_cfg());
        auto r = s.load();
        CHECK(r.file_found && r.corrupt && r.bad_kept);
        CHECK(!exists(path) && slurp(path + ".bad") == garbage);
        auto e = s.effective();
        CHECK(e.serve_enabled && e.mdns_enabled && e.status_page_enabled && e.port == 19420);
        CHECK(s.set_bool(SettingKey::StatusPageEnabled, false) == SetResult::Ok);   // writes a fresh file
        CHECK(exists(path) && slurp(path + ".bad") == garbage);

        // Valid JSON that is not an object, an empty file. The newest one is .bad, the older ones stay under a name with a time.
        for (const char* bad : {"[1,2,3]", "", "\"text\"", "null"}) {
            spit(path, bad);
            SettingsStore c(path, env_cfg());
            auto rr = c.load();
            CHECK(rr.corrupt && rr.bad_kept && !exists(path) && slurp(path + ".bad") == bad);
            CHECK(c.effective().serve_enabled);
        }
        {
            std::multiset<std::string> kept;
            auto file = std::filesystem::u8path(path);
            for (auto& e : std::filesystem::directory_iterator(file.parent_path()))
                if (e.path().filename().u8string().rfind(file.filename().u8string() + ".bad-", 0) == 0)
                    kept.insert(slurp(e.path().u8string()));
            CHECK((kept == std::multiset<std::string>{garbage, "[1,2,3]", "", "\"text\""}));
        }
        // Present but not readable: not damaged, and nothing is touched.
#ifndef _WIN32
        if (::getuid() != 0)
#endif
        {
            spit(path, "{\"version\":1}");
#ifdef _WIN32
            HANDLE lock = CreateFileW(platform::win_path(path).c_str(), GENERIC_READ, 0, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            CHECK(lock != INVALID_HANDLE_VALUE);
#else
            ::chmod(path.c_str(), 0);
#endif
            SettingsStore c(path, env_cfg());
            auto rr = c.load();
            CHECK(rr.unreadable && !rr.corrupt && exists(path) && slurp(path + ".bad") == "null");
#ifdef _WIN32
            if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
#else
            ::chmod(path.c_str(), 0600);
#endif
            CHECK(slurp(path) == "{\"version\":1}");
            fileops::unlink(path.c_str());
        }
        // Persisted lan_only + corrupt file: still lan_only (fail closed); serve/mDNS/status keep headless defaults.
        {
            SettingsStore a(path, env_cfg());
            a.load();
            CHECK(a.set_bind_mode(BindMode::LanOnly) == SetResult::Ok && a.set_bool(SettingKey::ServeEnabled, false) == SetResult::Ok);
            std::string good = slurp(path);
            spit(path, good.substr(0, good.size() / 2));   // truncated mid-write
            SettingsStore b(path, env_cfg());
            auto rb = b.load();
            CHECK(rb.corrupt && rb.bad_kept);
            bool fb = false;
            for (auto& w : rb.warnings) if (w == "settings_fallback_bind_mode") fb = true;
            CHECK(fb);
            auto eb = b.effective();
            CHECK(eb.bind_mode == BindMode::LanOnly);
            CHECK(eb.serve_enabled && eb.mdns_enabled && eb.status_page_enabled);   // reachable to be fixed
            // Unrelated save after the corrupt start, then restart: still lan_only.
            CHECK(b.set_bool(SettingKey::StatusPageEnabled, false) == SetResult::Ok);
            SettingsStore b2(path, env_cfg());
            CHECK(!b2.load().corrupt && b2.effective().bind_mode == BindMode::LanOnly && !b2.effective().status_page_enabled);
            // An env bind override still wins over the fallback.
            ::setenv("FIDENNE_BIND_MODE", "lan_and_tailscale", 1);
            SettingsStore c2(path, env_cfg());
            spit(path, "garbage");
            c2.load();
            CHECK(c2.effective().bind_mode == BindMode::LanAndTailscale && c2.effective().is_locked(SettingKey::BindMode));
            ::unsetenv("FIDENNE_BIND_MODE");
        }
        // An oversized file counts as corrupt too.
        spit(path, std::string(70 * 1024, ' '));
        SettingsStore big(path, env_cfg());
        CHECK(big.load().corrupt && !exists(path));
        fileops::unlink((path + ".bad").c_str());
    }

    // Wrong-typed or out-of-range keys are ignored one by one; the rest of the file still applies.
    {
        spit(path, "{\"serve_enabled\":\"yes\",\"mdns_enabled\":false,\"port\":22,\"bind_mode\":\"open\",\"future_key\":{\"x\":1}}");
        SettingsStore s(path, env_cfg());
        auto r = s.load();
        CHECK(!r.corrupt && !exists(path + ".bad"));
        CHECK(r.warnings.size() == 4);               // 3 invalid keys + the bind fallback
        auto e = s.effective();
        CHECK(e.serve_enabled);                      // invalid -> default
        CHECK(!e.mdns_enabled);                      // valid -> applied
        CHECK(e.port == 19420 && e.bind_mode == BindMode::LanOnly);   // invalid bind_mode fails closed
        CHECK(slurp(path).find("lan_only") == std::string::npos);     // load() itself writes nothing
        // An unrelated save makes the fallback durable; a restart (reload) stays lan_only.
        CHECK(s.set_bool(SettingKey::MdnsEnabled, true) == SetResult::Ok);
        CHECK(slurp(path).find("\"bind_mode\": \"lan_only\"") != std::string::npos);
        CHECK(s.effective().bind_mode == BindMode::LanOnly);
        {
            SettingsStore restarted(path, env_cfg());
            auto rr = restarted.load();
            CHECK(!rr.corrupt && rr.warnings.empty());
            CHECK(restarted.effective().bind_mode == BindMode::LanOnly);
        }
        CHECK(s.set_bind_mode(BindMode::LanAndTailscale) == SetResult::Ok);   // explicit choice replaces the fallback
        CHECK(s.effective().bind_mode == BindMode::LanAndTailscale);
    }

    // A failed write (directory missing) is reported and leaves the in-memory state unchanged.
    {
        SettingsStore s(dir + "/missing/settings.json", env_cfg());
        s.load();
        CHECK(s.set_bool(SettingKey::MdnsEnabled, false) == SetResult::WriteFailed);
        CHECK(s.mdns_enabled());
    }

#ifndef _WIN32
    // Atomic write hardening: a stale 0644 temp file and a symlinked temp file are not reused or followed.
    {
        std::string tmp = path + ".tmp" + std::to_string(::getpid());
        fileops::unlink(path.c_str());
        fileops::unlink((path + ".bad").c_str());
        std::string victim = dir + "/victim.txt";
        spit(victim, "victim-original");
        ::chmod(victim.c_str(), 0644);

        // stale temp, mode 0644, wrong content
        { int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644); CHECK(fd >= 0); if (fd >= 0) { (void)!::write(fd, "stale", 5); ::close(fd); } }
        ::chmod(tmp.c_str(), 0644);
        SettingsStore s(path, env_cfg());
        s.load();
        CHECK(s.set_bool(SettingKey::MdnsEnabled, false) == SetResult::Ok);
        struct stat st{};
        CHECK(::stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
        CHECK(slurp(path).find("stale") == std::string::npos && slurp(path).find("mdns_enabled") != std::string::npos);

        // symlinked temp pointing at a victim file
        CHECK(::symlink(victim.c_str(), tmp.c_str()) == 0);
        CHECK(s.set_bool(SettingKey::StatusPageEnabled, false) == SetResult::Ok);
        CHECK(slurp(victim) == "victim-original");
        CHECK(::stat(victim.c_str(), &st) == 0 && (st.st_mode & 0777) == 0644);
        CHECK(::stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
        CHECK(slurp(path).find("status_page_enabled") != std::string::npos);
        fileops::unlink(victim.c_str());
    }

#endif
    CHECK(count_tmp_files(dir) == 0);   // no temp files left behind

#ifdef _WIN32
    std::filesystem::remove_all(platform::win_path(dir));
#else
    std::string rm = "rm -rf " + dir;
    (void)!std::system(rm.c_str());
#endif
    std::printf("settings tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
