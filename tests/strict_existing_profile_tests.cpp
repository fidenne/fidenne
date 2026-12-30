// SPDX-License-Identifier: Apache-2.0
// Windows-only synthetic profile. No service, network, database or actual music paths.
#ifdef _WIN32
#include "core/settings.hpp"
#include "common/util.hpp"
#include "platform/fspath.hpp"
#include "json.hpp"

#include <chrono>
#include <filesystem>
#include <cstdio>

namespace fs = std::filesystem;
using namespace fidenne;
using platform::InstanceLock;
#define REQUIRE(c) do { if (!(c)) { std::fprintf(stderr, "strict profile test failed at %d\n", __LINE__); return 1; } } while (0)

static bool write_fixture(const std::string& path, const std::string& text) {
    return platform::write_file_atomic(path, reinterpret_cast<const uint8_t*>(text.data()), text.size(), 0600);
}

static std::string contents(const std::string& path) {
    auto b = platform::read_file_bounded(path, 128 * 1024);
    return b ? std::string(b->begin(), b->end()) : std::string();
}

int main() {
    auto dir = fs::temp_directory_path() /
        ("fidenne-strict-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    REQUIRE(fs::create_directory(dir));
    Config cfg;
    cfg.host_type = "app";
    cfg.config_dir = dir.u8string();
    cfg.env_locked = {"music_roots", "serve_enabled", "bind_mode", "port", "mdns_enabled",
                      "status_page_enabled", "max_streams", "max_transcodes"};
    cfg.max_stream_devices = 2;
    cfg.max_transcodes = 1;
    cfg.mdns_enabled = true;
    cfg.serve_enabled = true;
    cfg.music_roots = {cfg.config_dir + "/synthetic"};
    const auto file = cfg.settings_json();
    const auto lock_path = cfg.config_dir + "/core.lock";
    const auto bad = file + ".bad";
    REQUIRE(!InstanceLock().take_existing_profile(cfg.config_dir));
    REQUIRE(!platform::exists(lock_path));
    REQUIRE(write_fixture(lock_path, "unchanged"));
    REQUIRE(write_fixture(bad, "retained"));
    REQUIRE(!InstanceLock().take_existing_profile(cfg.config_dir + "/.."));
    REQUIRE(!InstanceLock().take_existing_profile(cfg.config_dir + "/."));
    REQUIRE(!InstanceLock().take_existing_profile(cfg.config_dir + ":stream"));
    SettingsStore writer(file, cfg);
    auto read = [&](const std::string& pin, const EffectiveSettings& expected, const std::vector<std::string>& roots) {
        InstanceLock lock;
        if (!lock.take_existing_profile(cfg.config_dir)) return false;
        SettingsStore fresh(file, cfg);
        return fresh.load_existing(lock, pin, expected, roots);
    };
    REQUIRE(!read(std::string(64, '0'), writer.effective(), cfg.music_roots));
    REQUIRE(!platform::exists(file));
    REQUIRE(writer.set_name("Synthetic") == SetResult::Ok);
    auto approved = writer.effective();
    const auto original = contents(file);
    REQUIRE(!original.empty() && original.find("music_roots") == std::string::npos);
    const auto pin = to_hex(sha256(original));
    {
        InstanceLock lock, other;
        REQUIRE(lock.take_existing_profile(cfg.config_dir));
        REQUIRE(!other.take_existing_profile(cfg.config_dir));
        SettingsStore fresh(file, cfg);
        REQUIRE(fresh.load_existing(lock, pin, approved, cfg.music_roots));
        REQUIRE(fresh.effective().name == "Synthetic" && fresh.serve_enabled());
        REQUIRE(fresh.roots_locked() && fresh.env_roots() == cfg.music_roots);
        REQUIRE(!platform::rename_replace(file, file + ".moved"));
        REQUIRE(contents(file) == original);
        lock.finish_existing_startup();
        REQUIRE(!other.take_existing_profile(cfg.config_dir));
        REQUIRE(write_fixture(file, original));
    }
    REQUIRE(!read(std::string(64, '0'), approved, cfg.music_roots));
    REQUIRE(!read(pin, approved, {}));
    REQUIRE(!read(pin, approved, {cfg.config_dir + "/different"}));
    auto changed = approved;
    changed.serve_enabled = false;
    REQUIRE(!read(pin, changed, cfg.music_roots));
    changed = approved;
    changed.port++;
    REQUIRE(!read(pin, changed, cfg.music_roots));
    for (bool unlocked : {false, true}) {
        Config invalid = cfg;
        if (unlocked) invalid.env_locked.pop_back();
        else invalid.serve_enabled = false;
        InstanceLock lock;
        REQUIRE(lock.take_existing_profile(cfg.config_dir));
        SettingsStore fresh(file, invalid);
        SettingsStore matching(file, invalid);
        REQUIRE(!matching.load().corrupt);
        REQUIRE(!fresh.load_existing(lock, pin, matching.effective(), cfg.music_roots));
    }
    REQUIRE(writer.set_int(SettingKey::ArtCacheMb, 256) == SetResult::Ok);
    REQUIRE(!read(pin, approved, cfg.music_roots));
    REQUIRE(read(to_hex(sha256(contents(file))), writer.effective(), cfg.music_roots));

    auto rejected = [&](const std::string& data) {
        return write_fixture(file, data) && !read(to_hex(sha256(data)), approved, cfg.music_roots) &&
               contents(file) == data && contents(bad) == "retained" && contents(lock_path) == "unchanged";
    };
    REQUIRE(rejected("{"));
    REQUIRE(rejected(std::string(65537, 'x')));
    REQUIRE(rejected(original + std::string(1, '\0')));
    REQUIRE(rejected("{\"version\":1,\"version\":1}"));
    for (auto item : {R"({"music_roots":[{"path":"relative","origin":"user"}]})",
                      R"({"music_roots_dismissed":[false]})", R"({"port":2})",
                      R"({"bind_mode":"unknown"})", R"({"version":2})", R"({"unknown":1})"}) {
        auto j = nlohmann::json::parse(original);
        j.update(nlohmann::json::parse(item));
        REQUIRE(rejected(j.dump(2) + "\n"));
    }
    REQUIRE(write_fixture(file, original));
    fs::create_hard_link(fs::u8path(file), dir / "second");
    REQUIRE(!read(pin, approved, cfg.music_roots));
    REQUIRE(fs::remove(dir / "second"));
    REQUIRE(contents(file) == original && contents(bad) == "retained");
    REQUIRE(fs::remove(fs::u8path(file)));
    REQUIRE(fs::remove(fs::u8path(bad)));
    REQUIRE(fs::remove(fs::u8path(lock_path)));
    REQUIRE(fs::remove(dir)); // no .bad-*, temporary, backup or renamed files
    return 0;
}
#endif
