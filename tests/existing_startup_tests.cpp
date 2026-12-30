// SPDX-License-Identifier: Apache-2.0
// Synthetic local files only. No daemon, listeners, real parent or profile discovery.
#ifdef _WIN32
#include "daemon/existing_startup.hpp"
#include "core/authdb.hpp"
#include "common/util.hpp"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>

namespace fs = std::filesystem;
using namespace fidenne;
using namespace fidenne::daemon;

#define REQUIRE(c) do { if (!(c)) { std::fprintf(stderr, "existing startup failed at %d\n", __LINE__); return 1; } } while (0)

static bool fixture(const std::string& path, const std::string& data) {
    return platform::write_file_atomic(path, reinterpret_cast<const uint8_t*>(data.data()), data.size(), 0600);
}

static std::map<std::string, std::string> inventory(const fs::path& dir) {
    std::map<std::string, std::string> result;
    for (const auto& item : fs::directory_iterator(dir)) {
        const auto name = item.path().filename().u8string();
        if (item.is_directory()) { result[name] = "directory"; continue; }
        std::ifstream file(item.path(), std::ios::binary);
        std::string bytes(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>{});
        result[name] = to_hex(sha256(bytes));
    }
    return result;
}

int main() {
    const auto dir = fs::temp_directory_path() /
        ("fidenne-startup-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(fs::create_directory(dir));
    ExistingLaunch input;
    Config& cfg = input.config;
    cfg.config_dir = dir.u8string();
    cfg.parent_pid = 101;
    cfg.host_type = "app";
    cfg.env_locked = {"music_roots", "serve_enabled", "bind_mode", "port", "mdns_enabled",
                      "status_page_enabled", "max_streams", "max_transcodes"};
    cfg.max_stream_devices = 2;
    cfg.max_transcodes = 1;
    cfg.bind_mode = BindMode::LanOnly;
    cfg.mdns_enabled = cfg.serve_enabled = true;
    cfg.music_roots = {cfg.config_dir + "/synthetic"};
    PriorApproval& prior = input.prior;
    prior.version = 1;
    prior.generation = 23;
    prior.parent_pid = cfg.parent_pid;
    prior.profile = cfg.config_dir;
    prior.roots = cfg.music_roots;
    input.current = [](const PriorApproval& p) { return p.generation == 23 && p.parent_pid == 101; };

    int ordinary_calls = 0, verified_calls = 0;
    auto ordinary = [&] { ++ordinary_calls; return 11; };
    auto verified = [&](const Config& c, const std::string& id) {
        ++verified_calls;
        platform::InstanceLock other;
        if (other.take_existing_profile(c.config_dir) || id != prior.core_id || c.bind_mode != BindMode::LanOnly ||
            !c.serve_enabled || c.music_roots != prior.roots || !c.mdns_enabled || c.status_page_enabled) return 21;
        for (const auto& path : {c.auth_db(), c.library_db(), c.settings_json()})
            if (platform::rename_replace(path, path + ".moved")) return 22;
        return 12;
    };
    auto rejected = [&](const ExistingLaunch& launch) {
        const auto before = inventory(dir);
        const auto calls = verified_calls;
        return dispatch_startup(StartupMode::ExistingOnly, &launch, ordinary, verified) == kStartupRejected &&
               calls == verified_calls && ordinary_calls == 1 && inventory(dir) == before;
    };
    REQUIRE(dispatch_startup(StartupMode::Ordinary, nullptr, ordinary, {}) == 11);
    REQUIRE(dispatch_startup(StartupMode::Ordinary, &input, ordinary, verified) == kStartupRejected);
    REQUIRE(dispatch_startup(StartupMode::Invalid, nullptr, ordinary, verified) == kStartupRejected);
    REQUIRE(dispatch_startup(StartupMode::ExistingOnly, nullptr, ordinary, verified) == kStartupRejected);
    REQUIRE(dispatch_startup(StartupMode::ExistingOnly, &input, ordinary, {}) == kStartupRejected);
    REQUIRE(ordinary_calls == 1 && verified_calls == 0 && fs::is_empty(dir));

    prior.core_id = prior.settings_sha256 = std::string(64, 'a');
    REQUIRE(rejected(input) && fs::is_empty(dir));
    REQUIRE(fixture(cfg.config_dir + "/core.lock", "existing"));
    REQUIRE(fixture(cfg.settings_json() + ".bad", "retain"));
    SettingsStore writer(cfg.settings_json(), cfg);
    REQUIRE(writer.set_name("Synthetic") == SetResult::Ok);
    prior.effective = writer.effective();
    prior.settings_sha256 = inventory(dir).at("settings.json");
    REQUIRE(rejected(input));
    {
        AuthDb db;
        EVP_PKEY* key = nullptr;
        Bytes secret;
        REQUIRE(db.open(cfg.auth_db(), "", nullptr, true) && db.load_identity(&key, prior.core_id, secret));
        pkey_free(key);
    }
    REQUIRE(rejected(input));
    {
        Db db;
        LibraryOpenReport report;
        REQUIRE(open_library_db(db, cfg.library_db(), cfg.backup_dir(), report));
    }
    {
        platform::InstanceLock lock;
        REQUIRE(lock.take_existing_profile(cfg.config_dir));
        SettingsStore fresh(cfg.settings_json(), cfg);
        REQUIRE(fresh.load_existing(lock, prior.settings_sha256, prior.effective, prior.roots));
        const auto files = lock.pin_existing_files();
        REQUIRE(files);
        prior.files = *files;
        REQUIRE(dispatch_startup(StartupMode::ExistingOnly, &input, ordinary, verified) == kStartupRejected);
    }
    const auto original = inventory(dir);
    REQUIRE(dispatch_startup(StartupMode::ExistingOnly, &input, ordinary, verified) == 12);
    REQUIRE(verified_calls == 1 && ordinary_calls == 1 && inventory(dir) == original);
    for (int n = 0; n < 12; ++n) {
        auto changed = input;
        switch (n) {
            case 0: changed.config.parent_pid++; break;
            case 1: changed.prior.generation++; break;
            case 2: changed.config.host_type = "headless"; break;
            case 3: changed.prior.profile += "/other"; break;
            case 4: changed.current = {}; break;
            case 5: changed.prior.core_id[0] = prior.core_id[0] == '0' ? '1' : '0'; break;
            case 6: changed.prior.version++; break;
            case 7: changed.warnings.push_back("bad"); break;
            case 8: changed.config.bind_mode = BindMode::LanAndTailscale; break;
            case 9: changed.prior.roots.push_back("not approved"); break;
            case 10: changed.prior.settings_sha256 = std::string(64, '0'); break;
            case 11: changed.config.env_locked.pop_back(); break;
        }
        REQUIRE(rejected(changed));
    }
    for (size_t i = 0; i < prior.files.size(); ++i) {
        auto changed = input;
        changed.prior.files[i][8] ^= 1;
        REQUIRE(rejected(changed));
    }
    int calls = 0;
    auto withdrawn = input;
    withdrawn.current = [&](const PriorApproval&) { return ++calls == 1; };
    REQUIRE(rejected(withdrawn) && calls == 2);
    // A pending write discovered after validation must still block handoff.
    calls = 0;
    auto late = input;
    const auto pending = cfg.library_db() + ".restore";
    late.current = [&](const PriorApproval&) { return ++calls == 1 || fixture(pending, "late"); };
    REQUIRE(dispatch_startup(StartupMode::ExistingOnly, &late, ordinary, verified) == kStartupRejected);
    REQUIRE(calls == 2 && fs::remove(fs::u8path(pending)));
    for (const auto& db : {cfg.auth_db(), cfg.library_db()}) {
        for (auto suffix : {"-wal", "-shm", "-journal", ".restore"}) {
            REQUIRE(fixture(db + suffix, "pending"));
            REQUIRE(rejected(input));
            REQUIRE(fs::remove(fs::u8path(db + suffix)));
        }
        const auto file = fs::u8path(db);
        fs::create_hard_link(file, dir / "second");
        REQUIRE(rejected(input));
        REQUIRE(fs::remove(dir / "second"));
        fs::rename(file, dir / "original");
        REQUIRE(fs::copy_file(dir / "original", file));
        REQUIRE(rejected(input));  // byte-identical replacement
        REQUIRE(fs::remove(file));
        fs::rename(dir / "original", file);
    }
    REQUIRE(inventory(dir) == original && verified_calls == 1 && ordinary_calls == 1);
    REQUIRE(dispatch_startup(StartupMode::ExistingOnly, &input, ordinary, verified) == 12);
    REQUIRE(verified_calls == 2 && inventory(dir) == original);
    REQUIRE(fixture(cfg.settings_json(), "{"));
    auto corrupt = input;
    corrupt.prior.settings_sha256 = inventory(dir).at("settings.json");
    REQUIRE(rejected(corrupt) && inventory(dir).at("settings.json.bad") == original.at("settings.json.bad"));
    for (const auto& file : original) REQUIRE(fs::remove(dir / fs::u8path(file.first)));
    REQUIRE(fs::remove(dir));
    return 0;
}
#endif
