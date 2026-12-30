// SPDX-License-Identifier: Apache-2.0
// settings.json through the platform layer (C-08): private file (0600 / user-only
// DACL), no temp left, corrupt file kept as .bad (an existing .bad is replaced),
// Korean / emoji / > 260-character config dirs. Runs on POSIX and Windows.
#include "core/settings.hpp"
#include "core/run_status.hpp"
#include "common/util.hpp"
#include "platform/fspath.hpp"
#include "platform/proc.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace fidenne;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static const char* kEnvVars[] = {"FIDENNE_SERVE_ENABLED", "FIDENNE_BIND_MODE", "FIDENNE_PORT", "FIDENNE_MDNS_ENABLED",
                                 "FIDENNE_BONJOUR_ENABLED", "FIDENNE_STATUS_PAGE_ENABLED", "FIDENNE_HOST_TYPE", "FIDENNE_CONFIG_DIR"};

static void clear_env() {
    for (auto k : kEnvVars) {
#if defined(_WIN32)
        _putenv_s(k, "");
#else
        ::unsetenv(k);
#endif
    }
}

static long long pid() {
#if defined(_WIN32)
    return _getpid();
#else
    return ::getpid();
#endif
}

static size_t tmp_files(const std::string& dir) {
    std::vector<platform::DirEntry> es;
    platform::list_dir(dir, es);
    size_t n = 0;
    for (auto& e : es) if (e.name.find(".tmp") != std::string::npos) ++n;
    return n;
}

static void spit(const std::string& p, const std::string& s) {
    write_file_atomic(p, reinterpret_cast<const uint8_t*>(s.data()), s.size(), 0600);
}

static void run_in(const std::string& dir) {
    {
        const std::string marker = dir + "/core.run";
        RunStatus first;
        first.begin(dir);
        CHECK(platform::private_to_user(marker));
        CHECK(first.snapshot(false, false, false)["previous"] == "unknown");
        first.finish(false);
        RunStatus second;
        second.begin(dir);
        CHECK(second.snapshot(false, false, false)["previous"] == "clean");
        spit(marker, "unrelated");
        second.finish(false);
        auto contents = read_file_bounded(marker, 16);
        CHECK(contents && std::string(contents->begin(), contents->end()) == "unrelated");
        CHECK(platform::remove_file(marker));
    }
    std::vector<std::string> w;
    Config env = Config::from_env(&w);
    std::string path = dir + "/settings.json";
    {
        SettingsStore s(path, env);
        auto rep = s.load();
        CHECK(!rep.file_found && !rep.corrupt);
        CHECK(s.set_bool(SettingKey::MdnsEnabled, false) == SetResult::Ok);
        CHECK(s.set_port(20000) == SetResult::Ok);
        CHECK(platform::exists(path));
        CHECK(platform::private_to_user(path));
        CHECK(tmp_files(dir) == 0);
    }
    {
        SettingsStore s(path, env);
        auto rep = s.load();
        CHECK(rep.file_found && !rep.corrupt);
        CHECK(!s.mdns_enabled() && s.effective().port == 20000);
        CHECK(s.set_bool(SettingKey::MdnsEnabled, true) == SetResult::Ok);   // replace over an existing file
        CHECK(platform::private_to_user(path));
        CHECK(tmp_files(dir) == 0);
    }
    // Corrupt -> .bad kept, defaults; a second corruption keeps the old .bad under a name with a time.
    for (int round = 0; round < 2; ++round) {
        spit(path, round ? "[[[ second" : "{{{ not json");
        SettingsStore s(path, env);
        auto rep = s.load();
        CHECK(rep.corrupt && rep.bad_kept);
        CHECK(!platform::exists(path) && platform::exists(path + ".bad"));
        auto bad = read_file_bounded(path + ".bad", 1024);
        CHECK(bad && std::string(bad->begin(), bad->end()) == (round ? "[[[ second" : "{{{ not json"));
    }
    platform::remove_file(path + ".bad");
    platform::remove_file(path);
}

int main() {
    clear_env();
    std::string base = platform::temp_dir() + "/fid-pset-" + std::to_string(pid()) + "-" + std::to_string(platform::mono_now_ms());
    std::string kdir = base + "/설정 🎛 FIDENNE";
    CHECK(mkdirs(kdir, 0700));
    CHECK(platform::private_to_user(kdir));
    run_in(kdir);

    std::string comp;
    for (int i = 0; i < 50; ++i) comp += "설";
    std::string longdir = kdir;
    std::vector<std::string> levels;
    for (int i = 0; i < 6; ++i) { longdir += "/" + comp + std::to_string(i); levels.push_back(longdir); }
    CHECK(mkdirs(longdir, 0700));
    CHECK(longdir.size() > 260 * 2);
    run_in(longdir);

    for (auto it = levels.rbegin(); it != levels.rend(); ++it) platform::remove_dir(*it);
    platform::remove_dir(kdir);
    platform::remove_dir(base);
    std::printf("platform settings tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
