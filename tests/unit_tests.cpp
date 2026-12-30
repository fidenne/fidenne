// SPDX-License-Identifier: Apache-2.0
// Small self-contained unit tests (no framework, so no extra dependency).
#include "common/config.hpp"
#include "common/util.hpp"
#include "core/admin.hpp"
#include "core/admin_rpc.hpp"
#include "core/authdb.hpp"
#include "core/diag.hpp"
#include "core/host_checks.hpp"
#include "core/media.hpp"
#include "core/server.hpp"
#include "library/library.hpp"
#include "library/probe.hpp"
#include "net/http_status.hpp"
#include "net/iface.hpp"
#include "net/wake.hpp"
#include "platform/ifaces.hpp"
#include "platform/fspath.hpp"
#include "json.hpp"
#include "fuzz/mem_stream.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <poll.h>
#endif

using namespace fidenne;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static void test_android_playback_platform() {
    CHECK(valid_platform("android"));
    CHECK(!valid_platform("Android"));
    CHECK(!valid_platform(""));
    TrackRow t;
    t.codec = "flac";
    t.sample_rate_hz = 48000;
    t.channels = 2;
    for (const char* platform : {"android", "ios", "windows"}) {
        CHECK(valid_platform(platform));
        CHECK(tiers_json(t, platform).at("original") == "ok");
        CHECK(decide_tier(t, "original", platform, 0).accepted);
    }
    t.is_dsd = true;
    CHECK(tiers_json(t, "android").at("original") == "dsd");
    CHECK(!decide_tier(t, "opus-128", "android", 0).accepted);
    t.is_dsd = false;
    t.channels = 6;
    CHECK(tiers_json(t, "android").at("original") == "channels");
    CHECK(!decide_tier(t, "opus-256", "android", 0).accepted);
    t.channels = 2;
    CHECK(decide_tier(t, "opus-128", "android", 0).transcode);
    for (const char* codec : {"alac", "aac"}) {
        t.codec = codec;
        CHECK(tiers_json(t, "android").at("original") == "unsupported");
        CHECK(!decide_tier(t, "opus-256", "android", 0).accepted);
        CHECK(decide_tier(t, "original", "ios", 0).accepted);
        CHECK(!decide_tier(t, "original", "windows", 0).accepted);
    }
}

// Which 32 KiB of a file say something about the recording. Encoded silence repeats one frame: it does not.
static void test_telling_sample() {
    const size_t n = 32 * 1024;
    CHECK(!telling_sample(std::vector<uint8_t>(n, 0)));
    CHECK(!telling_sample(std::vector<uint8_t>(n, 0x69)));   // DSD
    std::vector<uint8_t> frame = {0xFF, 0xFB, 0x92, 0x64}, mp3, noise(n);
    frame.resize(36, 0);
    for (char c : std::string("LAME3.100")) frame.push_back(uint8_t(c));
    frame.resize(418, 0x55);
    while (mp3.size() < n) mp3.insert(mp3.end(), frame.begin(), frame.end());
    mp3.resize(n);
    CHECK(!telling_sample(mp3));
    uint32_t x = 2463534242u;
    for (auto& b : noise) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; b = uint8_t(x); }
    CHECK(telling_sample(noise));
    CHECK(!telling_sample({1, 2, 3}) && !telling_sample({}));
    std::vector<uint8_t> some(noise.begin(), noise.begin() + 130);   // 127 windows; one byte more makes 128
    CHECK(!telling_sample(some));
    some.push_back(noise[130]);
    CHECK(telling_sample(some));
}

static void test_ts_env(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value) ::setenv(name, value, 1);
    else ::unsetenv(name);
#endif
}

struct TsEnvGuard {
    std::string value;
    bool had = false;
    TsEnvGuard() {
        const char* v = std::getenv("FIDENNE_TEST_TS_IFACE");
        had = v != nullptr;
        if (v) value = v;
    }
    ~TsEnvGuard() { test_ts_env("FIDENNE_TEST_TS_IFACE", had ? value.c_str() : nullptr); }
};

static std::vector<LocalAddr> pick(std::initializer_list<IfaceIp> in, bool include_tailscale = true) {
    return pick_addrs(std::vector<IfaceIp>(in), include_tailscale);
}

static bool binds(const std::vector<LocalAddr>& v, const std::string& ip) {
    for (const auto& a : v) if (a.ip == ip) return true;
    return false;
}

static void test_iface_addrs() {
    TsEnvGuard guard;
    test_ts_env("FIDENNE_TEST_TS_IFACE", nullptr);

    CHECK(pick({{"eth0", "100.70.1.2"}}).empty());
#if defined(_WIN32)
    auto win = pick({{"Tailscale", "100.70.1.2"}});
    CHECK(win.size() == 1 && win[0].ifname == "Tailscale" && win[0].cls == AddrClass::Tailscale);
    CHECK(is_tailscale_iface("Tailscale", {}));
    CHECK(is_tailscale_iface("Tailscale 2", {"100.70.1.2"}));
    CHECK(!is_tailscale_iface("tailscale0", {}));
    const char* ts_if = "Tailscale";
#else
    auto ts4 = pick({{"tailscale0", "100.70.1.2"}});
    CHECK(ts4.size() == 1 && ts4[0].ifname == "tailscale0" && ts4[0].cls == AddrClass::Tailscale);
    auto ts6 = pick({{"tailscale0", "fd7a:115c:a1e0::1"}});
    CHECK(ts6.size() == 1 && ts6[0].cls == AddrClass::Tailscale);
    CHECK(pick({{"utun4", "100.70.1.2"}}).empty());
    auto utun4 = pick({{"utun4", "100.70.1.2"}, {"utun4", "fd7a:115c:a1e0::9"}});
    CHECK(utun4.size() == 2 && binds(utun4, "100.70.1.2") && binds(utun4, "fd7a:115c:a1e0::9"));
    CHECK(is_tailscale_iface("tailscale0", {}));
    CHECK(!is_tailscale_iface("utun4", {"100.70.1.2"}));
    CHECK(is_tailscale_iface("utun4", {"100.70.1.2", "fd7a:115c:a1e0::9"}));
    const char* ts_if = "tailscale0";
#endif
    auto lan_only = pick({{ts_if, "100.70.1.2"}, {"eth0", "192.168.1.2"}}, false);
    CHECK(lan_only.size() == 1 && binds(lan_only, "192.168.1.2"));
#if defined(__linux__)
    auto docker_beside = pick({{"eth0", "192.168.1.2"}, {"docker0", "172.17.0.1"}});
    CHECK(docker_beside.size() == 1 && docker_beside[0].ifname == "eth0" && docker_beside[0].ip == "192.168.1.2");
    auto docker_names = pick({{"eth0", "192.168.1.2"}, {"br-0123456789ab", "172.18.0.1"},
                              {"br-ABCDEF012345", "172.20.0.1"}, {"veth9f", "10.88.0.1"},
                              {"br-nothex", "172.19.0.1"}});
    CHECK(docker_names.size() == 2 && binds(docker_names, "192.168.1.2") && binds(docker_names, "172.19.0.1"));
#endif
    auto docker_alone = pick({{"docker0", "172.17.0.1"}});
    CHECK(docker_alone.size() == 1 && docker_alone[0].ifname == "docker0");
}

static void test_ts_iface_hook() {
    TsEnvGuard guard;
    test_ts_env("FIDENNE_TEST_TS_IFACE", "eth0");
#ifdef FIDENNE_TEST_HOOKS
    const bool hooks_built = true;
#else
    // The hook lives in fid_platform: ask it whether this build compiled it in.
    const bool hooks_built = platform::test_ts_iface_hook("eth0");
#endif
    auto v = pick({{"eth0", "100.70.1.2"}});
    if (hooks_built) {
        CHECK(v.size() == 1 && v[0].cls == AddrClass::Tailscale);
        CHECK(pick({{"eth1", "100.70.1.2"}}).empty());
    } else {
        // A release build does not compile the hook: the variable has no effect.
        CHECK(v.empty());
    }
}

static bool wake_readable(WakeChannel& w) {
    if (!w.ok()) return false;
#ifdef _WIN32
    pollfd pf{Socket(w.native_fd()), POLLIN, 0};
#else
    pollfd pf{w.fd(), POLLIN, 0};
#endif
    int r = ::poll(&pf, 1, 0);
    return r > 0 && (pf.revents & POLLIN);
}

static void test_wake_channel() {
    WakeChannel w;
    CHECK(w.ok());
    if (!w.ok()) return;
    // Wake before wait: the read end is immediately readable.
    w.wake();
    CHECK(wake_readable(w));
    w.drain();
    CHECK(!wake_readable(w));
    // 10,000 wakes from 8 threads at once: none blocks, none loses the wake.
    constexpr int kThreads = 8, kTotal = 10000;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
        threads.emplace_back([&] {
            for (int i = 0; i < kTotal / kThreads; ++i) w.wake();
        });
    for (auto& t : threads) t.join();
    w.drain();
    CHECK(!wake_readable(w));
    // Wake after drain: readable again.
    w.wake();
    CHECK(wake_readable(w));
    w.drain();
    CHECK(!wake_readable(w));
}

static void test_tailscale_health() {
    TsEnvGuard guard;
    test_ts_env("FIDENNE_TEST_TS_IFACE", nullptr);
    struct EmptyFolders : FolderRoots {
        std::vector<FolderRoot> list() override { return {}; }
        bool roots_locked() override { return false; }
        std::vector<std::string> detection_bases() override { return {}; }
        CandidateList candidates(bool) override { return {}; }
        std::string add(const std::string&, bool, std::string&, bool&) override { return "not_found"; }
        std::string remove(const std::string&, int64_t&) override { return "not_found"; }
        std::string rescan(const std::string&, bool, bool&) override { return "not_found"; }
        bool scanning() override { return false; }
        bool set_rescan_interval_min(int) override { return true; }
    };
    struct FakeServer : ServerOps {
        std::vector<BoundAddress> addrs;
        bool serving() override { return true; }
        int port() override { return 19420; }
        std::vector<BoundAddress> bound_addresses() override { return addrs; }
        int active_streams() override { return 0; }
        int active_transcodes() override { return 0; }
        std::set<std::string> online_devices() override { return {}; }
        int device_sockets(const std::string&) override { return 0; }
        int close_device(const std::string&) override { return 0; }
        std::string open_pairing(int, Role, std::string&) override { return "pairing_closed"; }
        bool close_pairing() override { return false; }
        std::string issue_diag_ticket(const Caller&, nlohmann::json&) override { return "busy"; }
    };
    EmptyFolders folders;
    FakeServer server;
    for (auto& a : pick({{"eth0", "100.70.1.2"}}))
        server.addrs.push_back({a.ip, addr_class_name(a.cls)});
    AdminEnv env;
    env.folders = &folders;
    env.server = &server;
    env.host_type = "headless";
    env.started_ms = now_unix_ms();
    AdminRpc rpc(env);
    nlohmann::json ev = rpc.health_event();
    bool warned = false;
    if (ev.contains("warnings") && ev["warnings"].is_array())
        for (auto& w : ev["warnings"])
            if (w.is_string() && w.get<std::string>() == "tailscale_unbound") warned = true;
    CHECK(warned);
}

static bool has_warning(const std::vector<std::string>& v, const std::string& name) {
    return std::find(v.begin(), v.end(), name) != v.end();
}

static void write_host_file(const std::filesystem::path& p, const std::string& s) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f << s;
}

static void test_host_warnings() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path base = fs::path(platform::temp_dir()) / ("fidenne-host-checks-" + std::to_string(now_unix_ms()));
    for (int i = 1; fs::exists(base, ec); ++i)
        base = fs::path(platform::temp_dir()) / ("fidenne-host-checks-" + std::to_string(now_unix_ms()) + "-" + std::to_string(i));
    fs::create_directories(base, ec);
    const std::string mountinfo = (base / "mountinfo").string();
    const std::string sys_net = (base / "sys_net").string();
    const fs::path eth0 = fs::path(sys_net) / "eth0";
    write_host_file(eth0 / "ifindex", "2\n");
    write_host_file(eth0 / "iflink", "2\n");
    write_host_file(mountinfo,
                    "36 35 98:0 / / rw - ext4 /dev/sda1 rw\n"
                    "40 35 0:30 / /config rw - ext4 /dev/sdb1 rw\n");

    {
        // host network: iflink == ifindex -> no bridge warning
        HostCheckEnv e;
        e.mountinfo = mountinfo;
        e.sys_net = sys_net;
        e.config_dir = "/config";
        e.roots = {"/music"};
        e.addrs = {{"172.17.0.2", "eth0", AddrClass::Lan}};
        e.is_ro = [](const std::string&) { return true; };
        CHECK(!has_warning(host_warnings(e), "bridge_network"));
    }
    {
        // bridge network: 172.17.0.2 on eth0 with iflink != ifindex
        write_host_file(eth0 / "iflink", "5\n");
        HostCheckEnv e;
        e.mountinfo = mountinfo;
        e.sys_net = sys_net;
        e.config_dir = "/config";
        e.roots = {"/music"};
        e.addrs = {{"172.17.0.2", "eth0", AddrClass::Lan}};
        e.is_ro = [](const std::string&) { return true; };
        CHECK(has_warning(host_warnings(e), "bridge_network"));
    }
    {
        // macvlan: eth0 with iflink != ifindex, LAN address 192.168.1.5 -> no bridge warning
        HostCheckEnv e;
        e.mountinfo = mountinfo;
        e.sys_net = sys_net;
        e.config_dir = "/config";
        e.roots = {"/music"};
        e.addrs = {{"192.168.1.5", "eth0", AddrClass::Lan}};
        e.is_ro = [](const std::string&) { return true; };
        CHECK(!has_warning(host_warnings(e), "bridge_network"));
    }
    {
        // volume mounted at /config -> no config_not_persistent
        HostCheckEnv e;
        e.mountinfo = mountinfo;
        e.sys_net = sys_net;
        e.config_dir = "/config";
        e.is_ro = [](const std::string&) { return true; };
        CHECK(!has_warning(host_warnings(e), "config_not_persistent"));
        // a volume above the config folder (except /) also keeps it
        write_host_file(mountinfo,
                        "36 35 98:0 / / rw - ext4 /dev/sda1 rw\n"
                        "41 35 0:31 / /volume1 rw - ext4 /dev/sdb1 rw\n");
        e.config_dir = "/volume1/docker/fidenne-core/config";
        CHECK(!has_warning(host_warnings(e), "config_not_persistent"));
    }
    {
        // no volume (only / in mountinfo) -> config_not_persistent
        write_host_file(mountinfo, "36 35 98:0 / / rw - ext4 /dev/sda1 rw\n");
        HostCheckEnv e;
        e.mountinfo = mountinfo;
        e.sys_net = sys_net;
        e.config_dir = "/config";
        e.is_ro = [](const std::string&) { return true; };
        CHECK(has_warning(host_warnings(e), "config_not_persistent"));
    }
    {
        // writable vs read-only music root through is_ro
        write_host_file(mountinfo,
                        "36 35 98:0 / / rw - ext4 /dev/sda1 rw\n"
                        "40 35 0:30 / /config rw - ext4 /dev/sdb1 rw\n");
        HostCheckEnv ro, rw;
        ro.mountinfo = rw.mountinfo = mountinfo;
        ro.sys_net = rw.sys_net = sys_net;
        ro.config_dir = rw.config_dir = "/config";
        ro.roots = rw.roots = {"/music"};
        ro.is_ro = [](const std::string&) { return true; };
        rw.is_ro = [](const std::string&) { return false; };
        CHECK(!has_warning(host_warnings(ro), "music_mount_writable"));
        CHECK(has_warning(host_warnings(rw), "music_mount_writable"));
    }
    {
        // all three, in table order
        write_host_file(mountinfo, "36 35 98:0 / / rw - ext4 /dev/sda1 rw\n");
        HostCheckEnv e;
        e.mountinfo = mountinfo;
        e.sys_net = sys_net;
        e.config_dir = "/config";
        e.roots = {"/music"};
        e.addrs = {{"172.17.0.2", "eth0", AddrClass::Lan}};
        e.is_ro = [](const std::string&) { return false; };
        auto w = host_warnings(e);
        CHECK(w.size() == 3);
        if (w.size() == 3)
            CHECK(w[0] == "bridge_network" && w[1] == "config_not_persistent" && w[2] == "music_mount_writable");
    }
    {
        // unreadable/missing files -> returns {} (no crash)
        HostCheckEnv e;
        e.mountinfo = (base / "missing-mountinfo").string();
        e.sys_net = (base / "missing-sys-net").string();
        e.config_dir = "/config";
        e.addrs = {{"172.17.0.2", "eth0", AddrClass::Lan}};
        auto w = host_warnings(e);
        CHECK(w.empty());
    }
    fs::remove_all(base, ec);
}

// ---------------------------------------------------------------- A-02 app-host additions + pipe status/playing
static void test_config_max_stream_devices() {
    const char* kVar = "FIDENNE_MAX_STREAM_DEVICES";
    const char* old = std::getenv(kVar);
    const bool had = old != nullptr;
    const std::string old_value = old ? old : "";

    auto set = [&](const char* v) { test_ts_env(kVar, v); };
    auto no_warning = [](const std::vector<std::string>& w) {
        return !has_warning(w, "invalid_FIDENNE_MAX_STREAM_DEVICES");
    };

    set(nullptr);
    {
        std::vector<std::string> w;
        Config c = Config::from_env(&w);
        CHECK(c.max_stream_devices == 0 && no_warning(w));
    }
    set("0");
    {
        std::vector<std::string> w;
        Config c = Config::from_env(&w);
        CHECK(c.max_stream_devices == 0 && no_warning(w));
    }
    set("2");
    {
        std::vector<std::string> w;
        Config c = Config::from_env(&w);
        CHECK(c.max_stream_devices == 2 && no_warning(w));
    }
    set("16");
    {
        std::vector<std::string> w;
        Config c = Config::from_env(&w);
        CHECK(c.max_stream_devices == 16 && no_warning(w));
    }
    for (const char* bad : {"-1", "17", "99", "abc", "2x"}) {
        set(bad);
        std::vector<std::string> w;
        Config c = Config::from_env(&w);
        CHECK(c.max_stream_devices == 0 && has_warning(w, "invalid_FIDENNE_MAX_STREAM_DEVICES"));
    }

    if (had) test_ts_env(kVar, old_value.c_str());
    else test_ts_env(kVar, nullptr);
}

static void test_max_stream_devices_limit() {
    // active pairs are (device_id, is_diag).
    std::vector<std::pair<std::string, bool>> active;
    CHECK(Server::can_start_device_stream(active, "A", 0));   // 0 / negative = unlimited
    CHECK(Server::can_start_device_stream(active, "A", -1));
    CHECK(Server::can_start_device_stream(active, "A", 2));

    active.push_back({"A", false});
    CHECK(Server::can_start_device_stream(active, "A", 2));
    active.push_back({"A", false});                           // A: two streams, still one device
    CHECK(!Server::can_start_device_stream(active, "A", 2));
    CHECK(Server::can_start_device_stream(active, "B", 2));
    active.push_back({"B", false});                           // A + B = limit 2
    CHECK(!Server::can_start_device_stream(active, "C", 2));
    CHECK(Server::can_start_device_stream(active, "B", 2));   // B second stream still allowed
    CHECK(Server::can_start_device_stream(active, "C", 0));   // unlimited devices at limit 0

    // Diag streams do not count as devices.
    active.push_back({"C", true});
    CHECK(!Server::can_start_device_stream(active, "D", 2));
    std::vector<std::pair<std::string, bool>> one_track{{"A", false}, {"D", true}};
    CHECK(Server::can_start_device_stream(one_track, "C", 2));
    CHECK(!Server::can_start_device_stream(one_track, "B", 1));
    CHECK(Server::can_start_device_stream(one_track, "A", 1));

    // Device A opens another track while max_streams still bounds streams_.size().
    std::vector<std::pair<std::string, bool>> four{{"A", false}, {"A", false}, {"B", false}, {"C", false}};
    CHECK(Server::can_start_device_stream(four, "B", 3));
}

static void test_playing_track_lifecycle() {
    int starts = 0;
    bool success = false;
    auto sink = on_first_audio([&](const uint8_t*, size_t) { return success; }, [&] { ++starts; });
    const uint8_t sample = 0;
    CHECK(!sink(&sample, 1) && starts == 0);
    success = true;
    CHECK(sink(&sample, 0) && starts == 0);
    CHECK(sink(&sample, 1) && starts == 1);
    CHECK(sink(&sample, 1) && starts == 1);
    std::map<std::string, PlayingTrack> playing;
    PlayingTrack p1 = make_playing_track("Song 1", "Artist 1", "/music/one.flac", 1000, 1, 5000);
    CHECK(p1.title == "Song 1" && p1.artist == "Artist 1" && p1.path == "/music/one.flac");
    CHECK(p1.started_ms == 5000 && p1.expires_ms == 5000 + 1000 + 5000 && p1.stream_id == 1);
    playing["A"] = p1;

    // duration > 0: normal stream end leaves it in place until expiry.
    playing_stream_ended(playing, "A", 1);
    CHECK(playing.count("A") == 1 && playing["A"].title == "Song 1");
    playing_stream_ended(playing, "A", 99);   // another stream's end does not clear it
    CHECK(playing.count("A") == 1);

    // Another song of the same device replaces it; duration <= 0 clears on its own stream end.
    PlayingTrack p2 = make_playing_track("Song 2", "Artist 2", "/music/two.flac", 0, 2, 6000);
    CHECK(p2.expires_ms == 0 && p2.started_ms == 6000);
    playing["A"] = p2;
    CHECK(playing["A"].title == "Song 2");
    playing_stream_ended(playing, "A", 1);
    CHECK(playing.count("A") == 1);
    playing_stream_ended(playing, "A", 2);
    CHECK(playing.count("A") == 0);
    CHECK(make_playing_track("x", "y", "z", -5, 3, 10).expires_ms == 0);

    // Expired entries are omitted and pruned lazily.
    playing.clear();
    playing["A"] = make_playing_track("Song A", "Artist A", "/a.flac", 1000, 1, 1000);   // expires 7000
    playing["B"] = make_playing_track("Song B", "Artist B", "/b.flac", 0, 2, 1000);       // no expiry
    {   // another stream disconnect does not remove the entry
        playing_stream_ended(playing, "A", 2);
        CHECK(playing.count("A") == 1);
    }
    auto j = playing_json(playing, 6999);
    CHECK(j.size() == 2 && j["A"]["title"] == "Song A" && j["A"]["artist"] == "Artist A" &&
          j["A"]["path"] == "/a.flac" && !j["A"].contains("started_ms") && !j["A"].contains("stream_id"));
    j = playing_json(playing, 7000);
    CHECK(j.size() == 1 && !j.count("A") && j["B"]["title"] == "Song B");
    CHECK(playing.size() == 1 && !playing.count("A"));

    // Device disconnect / revoke removes its entry.
    playing_device_gone(playing, "B");
    CHECK(playing.empty() && playing_json(playing, 7000).empty());
}

static void test_admin_socket_additions() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path base = fs::path(platform::temp_dir()) /
                    ("fidenne-apphost-tests-" + std::to_string(now_unix_ms()));
    for (int i = 1; fs::exists(base, ec); ++i)
        base = fs::path(platform::temp_dir()) /
               ("fidenne-apphost-tests-" + std::to_string(now_unix_ms()) + "-" + std::to_string(i));
    fs::create_directories(base / "backups", ec);
    CHECK(!ec);
    const std::string owner = "cj5qbse1cv9eex70zn5s35jhf7";
    const std::string dev = "mgv4j81g0p579gqhwpm80zhfsx";
    const json wrong_types[] = {json(5), json(nullptr), json(true), json::array(), json::object()};

    {
        AuthDb auth;
        CHECK(auth.open((base / "auth.db").string(), (base / "backups").string()));
        Bytes pub{1, 2, 3};
        CHECK(auth.add_device(owner, pub, "h", Role::Admin));
        CHECK(auth.add_device(dev, pub, "h", Role::Listener));

        AdminEnv env;
        env.auth = &auth;
        env.core_id = "bc7fa23659e4f328c08dc2b7587fe092d545af5e06619964717411a32a305c42";
        env.host_type = "headless";
        AdminRpc rpc(env);

        // Network admin.devices.list must never carry `playing`.
        Caller c;
        c.device_id = owner;
        c.role = Role::Owner;
        AdminReply net = rpc.handle(c, "admin.devices.list", json::object());
        CHECK(net.result == "ok" && net.data["devices"].is_array() && net.data["devices"].size() == 2);
        for (auto& d : net.data["devices"]) CHECK(d.is_object() && !d.contains("playing"));

        // Local socket devices.rename (ADMIN.md §8): valid, wrong types, invalid values.
        auto sock = [&](const json& req) {
            auto r = rpc.socket_command(req);
            return r ? *r : json{{"none", true}};
        };
        json ok = sock({{"cmd", "devices.rename"}, {"device_id", dev}, {"name", "Living room"}});
        CHECK(ok["ok"] == true);
        auto row = auth.device(dev);
        CHECK(row && row->name && *row->name == "Living room");

        const json valid_req{{"cmd", "devices.rename"}, {"device_id", dev}, {"name", "Living room"}};
        CHECK(well_typed(valid_req));
        for (const char* key : {"device_id", "name"}) {
            for (const auto& bad : wrong_types) {
                json req = valid_req;
                req[key] = bad;
                CHECK(!well_typed(req));
                json r = sock(req);
                CHECK(r.is_object() && r["ok"] == false && r["error"] == "bad_request");
            }
        }
        const json bad_reqs[] = {
            json{{"cmd", "devices.rename"}, {"name", "No id"}},
            json{{"cmd", "devices.rename"}, {"device_id", dev}},
            json{{"cmd", "devices.rename"}, {"device_id", "short"}, {"name", "x"}},
            json{{"cmd", "devices.rename"}, {"device_id", dev}, {"name", "x"}, {"extra", "y"}},
            json{{"cmd", "devices.rename"}, {"device_id", ""}, {"name", "x"}},
            json{{"cmd", "devices.rename"}, {"device_id", std::string(41, 'a')}, {"name", "x"}},
            json{{"cmd", "devices.rename"}, {"device_id", dev}, {"name", ""}},
            json{{"cmd", "devices.rename"}, {"device_id", dev}, {"name", "bad\x01name"}},
        };
        for (const auto& req : bad_reqs) {
            json r = sock(req);
            CHECK(r.is_object() && r["ok"] == false && r["error"] == "bad_request");
        }
        row = auth.device(dev);
        CHECK(row && row->name && *row->name == "Living room");
        json nf = sock({{"cmd", "devices.rename"}, {"device_id", "0dgtfzpvec85wvmz5jrd5b4xvr"}, {"name", "x"}});
        CHECK(nf["ok"] == false && nf["error"] == "not_found");
        CHECK(!rpc.socket_command(json(5)).has_value());
        CHECK(!rpc.socket_command(json::array()).has_value());
    }
    {
        AuthDb app;
        CHECK(app.open((base / "auth.db").string(), (base / "backups").string(), nullptr, true));
        CHECK(!app.has_active_owner());
        auto row = app.device(owner);
        CHECK(row && row->role == Role::Admin);
        CHECK(app.make_owner(dev) == DbResult::Forbidden);
        CHECK(!app.add_owner("unexpected", {}, "h", {}, {}, nullptr));
        for (const auto& d : app.devices()) CHECK(d.role != Role::Owner);
    }
    {
        AuthDb headless;
        CHECK(headless.open((base / "auth.db").string()));
        CHECK(headless.has_active_owner());   // Opening in app mode did not rewrite ownership.
    }
    {
        AuthDb app;
        CHECK(app.open((base / "auth.db").string(), "", nullptr, true));
        CHECK(app.revoke(owner) == DbResult::Ok);
    }
    // One persistent index, with the share selection changed on restart.
    const auto path = (base / "library.db").string();
    const auto backup = (base / "backups").string();
    std::mutex mu;
    LibraryOpenReport report;
    std::string code;
    {
        Db db;
        CHECK(open_library_db(db, path, backup, report));
        CHECK(db.exec("INSERT INTO library_roots(root_id,canonical_path,status) VALUES('a','/a','online'),('b','/b','online');"
                      "INSERT INTO tracks(track_id,root_id,rel_path,file_size,mtime_ns,status,title,album_id,artist_id,artwork_hash)"
                      " VALUES('one','a',X'01',1,1,'online','Visible','aaa','aa','first'),"
                      " ('two','b',X'02',1,1,'online','Hidden','bbb','bb','second');"
                      "INSERT INTO artworks(artwork_hash,mime_type) VALUES('first','image/jpeg'),('second','image/jpeg');"
                      "INSERT INTO playlists VALUES('mix','Mix',0,0);"
                      "INSERT INTO playlist_items VALUES('mix',0,'two'),('mix',1,'one')"));
    }
    {
        Db db;
        CHECK(open_library_db(db, path, backup, report));
        CHECK(db.restrict_roots({{"a", "/a"}}));
        Library lib(db, mu);
        CHECK(lib.track("one") && !lib.track("two"));
        CHECK(lib.root_path("a") && !lib.root_path("b"));
        CHECK(lib.artwork("first") && !lib.artwork("second"));
        CHECK(lib.track_count() == 1 && lib.health_summary()["roots_online"] == 1);
        for (auto section : {"recent", "artists", "albums", "home"}) {
            auto r = lib.browse(section, "", "", 20, code);
            CHECK(r && (*r)["items"].size() == 1);
        }
        auto q = lib.search("Hidden", 20, code);
        CHECK(q && (*q)["tracks"].empty());
        q = lib.search("Visible", 20, code);
        CHECK(q && (*q)["tracks"].size() == 1);
        auto p = lib.playlist_list("", 5, code);
        CHECK(p && (*p)["items"][0]["track_ids"] == json::array({"one"}));
        CHECK(!lib.playlist_mutate("mix", "add", "two", 0, code) && code == "not_found");
        CHECK(lib.playlist_mutate("mix", "remove", "one", 0, code));
    }
    {
        Db db;
        CHECK(open_library_db(db, path, backup, report));
        CHECK(db.restrict_roots({{"a", "/a"}, {"b", "/b"}}));
        Library lib(db, mu);
        CHECK(lib.track_count() == 2 && lib.track("two") && lib.artwork("second"));
        auto p = lib.playlist_list("", 5, code);
        CHECK(p && (*p)["items"][0]["track_ids"] == json::array({"two"}));
    }
    {   // Unset env, no roots in settings. Re-admit just B while running.
        Db db;
        CHECK(open_library_db(db, path, backup, report));
        CHECK(db.restrict_roots({}, true));
        Library lib(db, mu);
        CHECK(!lib.track("one") && !lib.track("two") && lib.track_count() == 0);
        CHECK(!lib.artwork("second"));
        CHECK(db.admit_root("b", "/b"));
        CHECK(lib.track_count() == 1 && lib.track("two") && !lib.track("one"));
        CHECK(db.exec("UPDATE tracks SET status='missing' WHERE root_id='b';"
                      "DELETE FROM library_roots WHERE root_id='b'"));
        auto p = lib.playlist_list("", 5, code);
        CHECK(p && (*p)["items"][0]["track_ids"] == json::array({"two"}));
        CHECK(lib.track("two") && !lib.artwork("second"));
    }
    fs::remove_all(base, ec);
}

static void test_status_addresses_helper() {
    const char* host = std::getenv("FIDENNE_HOST_TYPE");
    const std::string saved = host ? host : "";
    test_ts_env("FIDENNE_HOST_TYPE", "docker");
    auto docker = Config::from_env(nullptr);
    CHECK(docker.docker && docker.host_type == "headless");
    test_ts_env("FIDENNE_HOST_TYPE", "app");
    auto app = Config::from_env(nullptr);
    CHECK(!app.docker && app.host_type == "app");
    test_ts_env("FIDENNE_HOST_TYPE", host ? saved.c_str() : nullptr);
#ifdef _WIN32
    CHECK(AdminRpc::folder_label(R"(C:\private\Music\)") == "Music");
    CHECK(AdminRpc::folder_label(R"(\\server\share\Music)") == "Music");
    CHECK(AdminRpc::folder_label(R"(\\server\share\)").empty());
    CHECK(AdminRpc::folder_label(R"(\\?\UNC\server\share)").empty());
    CHECK(AdminRpc::folder_label(R"(C:\)").empty());
#endif
    json bindings = json::array();
    bindings.push_back({{"ip", "192.0.2.10"}, {"port", 19420}, {"class", "lan"}});
    bindings.push_back({{"ip", "100.64.1.2"}, {"port", 19420}, {"class", "tailscale"}});
    bindings.push_back({{"ip", "192.0.2.10"}, {"port", 19420}, {"class", "lan"}});   // duplicate
    bindings.push_back({{"ip", 7}});
    bindings.push_back(json::object());
    bindings.push_back("bad");
    json a = unique_binding_addresses(bindings);
    json status = {{"addresses", a}, {"server", {{"bindings", bindings}}},
                   {"roots", json::array({json{{"path", "/private"}}})}};
    status["server"]["bindings"].erase(5);
    auto clean = diagnostic_status(status).dump();
    CHECK(clean.find("192.0.2.10") == std::string::npos && clean.find("100.64.1.2") == std::string::npos);
    CHECK(clean.find("/private") == std::string::npos && clean.find("addresses") == std::string::npos);
    CHECK(status["addresses"].size() == 2);
    CHECK(a.is_array() && a.size() == 2 && a[0] == "192.0.2.10" && a[1] == "100.64.1.2");
    CHECK(unique_binding_addresses(json::array()).is_array() && unique_binding_addresses(json::array()).empty());
    CHECK(unique_binding_addresses(json::object()).is_array() && unique_binding_addresses(json::object()).empty());
}

int main() {
    test_android_playback_platform();
    test_telling_sample();
    test_wake_channel();
    // Crockford base32 and base64url round trips.
    uint8_t raw[5] = {0xff, 0x00, 0x10, 0x80, 0x7f};
    std::string b = base64url(raw, 5);
    auto back = base64url_decode(b);
    CHECK(back && back->size() == 5 && (*back)[0] == 0xff && (*back)[4] == 0x7f);
    CHECK(!base64url_decode("ab+c"));
    CHECK(base32_crockford(raw, 5, true).size() == 8);

    // UTF-8 helpers.
    CHECK(utf8_valid("한글"));
    CHECK(!utf8_valid(std::string("\xc3\x28", 2)));
    CHECK(utf8_nfc("\xe1\x84\x92\xe1\x85\xa1\xe1\x86\xab").value_or("") == "\xed\x95\x9c");   // NFD 한 -> NFC
    CHECK(utf8_fold_key("Beyoncé ") == utf8_fold_key("BEYONCÉ"));   // case only; accents stay distinct

    // FTS query building quotes every token (no FTS syntax injection).
    CHECK(fts_query_from_text("abc def") == "\"abc\"* \"def\"*");
    CHECK(fts_query_from_text("a\"b OR") == "\"a\"* \"b\"* \"OR\"*");   // quote splits, OR stays a literal
    CHECK(fts_query_from_text("   ").empty());

    // Cursor encoding.
    auto off = decode_cursor(encode_cursor(40));
    CHECK(off && *off == 40);
    CHECK(!decode_cursor("zzz"));

    // Address classes (FR-NET bind policy).
    CHECK(classify_ip("192.168.1.10") == AddrClass::Lan);
    CHECK(classify_ip("172.20.0.5") == AddrClass::Lan);
    CHECK(classify_ip("172.32.0.5") == AddrClass::Other);
    CHECK(classify_ip("100.101.102.103") == AddrClass::Tailscale);
    CHECK(classify_ip("100.128.0.1") == AddrClass::Other);
    CHECK(classify_ip("fd7a:115c:a1e0::1") == AddrClass::Tailscale);
    CHECK(classify_ip("fd12:3456::1") == AddrClass::Lan);
    CHECK(classify_ip("8.8.8.8") == AddrClass::Other);
    CHECK(classify_ip("127.0.0.1") == AddrClass::Loopback);

    test_iface_addrs();
    test_ts_iface_hook();
    test_tailscale_health();
    test_host_warnings();
    test_config_max_stream_devices();
    test_max_stream_devices_limit();
    test_playing_track_lifecycle();
    test_admin_socket_additions();
    test_status_addresses_helper();

    // Tar writer produces a gzip stream.
    TarEntry e;
    e.name = "a.txt";
    e.data = "hello";
    std::string tgz = make_tar_gz({e});
    CHECK(tgz.size() > 20 && uint8_t(tgz[0]) == 0x1f && uint8_t(tgz[1]) == 0x8b);


    // ---- LAN status page (PROTOCOL.md 8.2) ----
    {
        StatusDoc doc;
        doc.name = "FIDENNE Core (NAS)"; doc.version = "0.2.0"; doc.state = "scanning";
        doc.tracks = 10234; doc.folders_online = 2; doc.uptime_sec = 5400;
        StatusProvider prov = [&] { return doc; };
        const std::string host = "Host: 192.0.2.10:19420\r\n\r\n";
        struct Case { std::string req; int status; };
        std::string pad(5000, 'a');
        std::string nul = "GET / HTTP/1.1\r\nHost: x";
        nul += '\0';
        nul += "y\r\n\r\n";
        const Case cases[] = {
            {"GET / HTTP/1.1\r\n" + host, 200},
            {"GET /status.json HTTP/1.1\r\n" + host, 200},
            {"HEAD /status.json HTTP/1.0\r\n" + host, 200},
            {"GET /status.json?x=1 HTTP/1.1\r\n" + host, 200},
            {"POST /status.json HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\n", 405},
            {"DELETE / HTTP/1.1\r\n" + host, 405},
            {"GET /admin HTTP/1.1\r\n" + host, 404},
            {"GET /../etc/passwd HTTP/1.1\r\n" + host, 404},
            {"GET / HTTP/2.0\r\n" + host, 400},
            {"GET /\r\n\r\n", 400},
            {"GET  / HTTP/1.1\r\n" + host, 400},
            {"GET / HTTP/1.1\r\nbad header\r\n\r\n", 400},
            {"GET / HTTP/1.1\r\n folded: x\r\n\r\n", 400},
            {"GET / HTTP/1.1\nHost: x\n\n", 400},
            {std::string("GET / HTTP/1.1\r\nHost: x\0y\r\n\r\n", 30), 400},
            {"GET / HTTP/1.1\r\nX-Pad: " + pad + "\r\n\r\n", 400},
            {"GET / HTTP/1.1\r\nHost: x", 400},
            {"get / HTTP/1.1\r\n" + host, 405},
            {"G\x01T / HTTP/1.1\r\n" + host, 400},
        };
        for (auto& c : cases) {
            MemStream in(reinterpret_cast<const uint8_t*>(c.req.data()), c.req.size());
            struct Sink : ByteStream {
                std::string got;
                int read(void*, size_t) override { return 0; }
                bool write_all(const void* p, size_t n) override { got.append(static_cast<const char*>(p), n); return true; }
            } out;
            int st = serve_http_status(in, out, prov);
            CHECK(st == c.status);
            CHECK(out.got.rfind("HTTP/1.1 " + std::to_string(c.status) + " ", 0) == 0);
            CHECK(out.got.find("Connection: close\r\n") != std::string::npos);
            CHECK(out.got.find("Cache-Control: no-store\r\n") != std::string::npos);
            CHECK(out.got.find("X-Content-Type-Options: nosniff\r\n") != std::string::npos);
            CHECK(out.got.find("Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'\r\n") != std::string::npos);
            if (c.status == 405) CHECK(out.got.find("Allow: GET, HEAD\r\n") != std::string::npos);
        }
        // Body of /status.json: contract keys only; HEAD sends no body.
        int st = 0;
        std::string r = http_status_reply("GET /status.json HTTP/1.1\r\nHost: x\r\n\r\n", prov, &st);
        CHECK(st == 200 && r.find("Content-Type: application/json\r\n") != std::string::npos);
        auto body = nlohmann::json::parse(r.substr(r.find("\r\n\r\n") + 4), nullptr, false);
        CHECK(body.is_object() && body.size() == 10);
        for (const char* k : {"service", "name", "version", "state", "scan_percent", "tracks", "folders_online", "folders_offline", "uptime_sec", "problems"})
            CHECK(body.contains(k));
        CHECK(body["scan_percent"].is_null() && body["state"] == "scanning" && body["tracks"] == 10234);
        for (const char* k : {"path", "paths", "folders", "label", "device", "devices", "device_name", "title", "address", "addresses", "ip", "core_id", "code", "claim_code"})
            CHECK(!body.contains(k));
        std::string hr = http_status_reply("HEAD /status.json HTTP/1.1\r\nHost: x\r\n\r\n", prov, &st);
        size_t body_len = r.size() - r.find("\r\n\r\n") - 4;
        CHECK(st == 200 && hr.size() + body_len == r.size() && hr.substr(hr.size() - 4) == "\r\n\r\n");
        CHECK(hr.find("Content-Length: " + std::to_string(r.size() - r.find("\r\n\r\n") - 4)) != std::string::npos);
        doc.state = "bogus";   // an unknown state never reaches the wire
        r = http_status_reply("GET /status.json HTTP/1.1\r\nHost: x\r\n\r\n", prov, &st);
        CHECK(r.find("\"state\":\"problem\"") != std::string::npos);
        doc.name = "<b>&\"x";   // user text is escaped in HTML
        r = http_status_reply("GET / HTTP/1.1\r\nHost: x\r\n\r\n", prov, &st);
        CHECK(r.find("<b>") == std::string::npos && r.find("&lt;b&gt;&amp;&quot;x") != std::string::npos);
        doc.state = "unclaimed";
        r = http_status_reply("GET / HTTP/1.1\r\nHost: x\r\n\r\n", prov, &st);
        CHECK(r.find("container log") != std::string::npos && r.find("<script") == std::string::npos);
        doc.state = "ready";
        r = http_status_reply("GET / HTTP/1.1\r\nHost: x\r\n\r\n", prov, &st);
        CHECK(r.find("container log") == std::string::npos);

        // Per-address rate limit: 5 per second, refills over time, addresses independent.
        StatusRateLimiter rl;
        int allowed = 0;
        for (int i = 0; i < 10; ++i) allowed += rl.allow("192.0.2.1", 1000) ? 1 : 0;
        CHECK(allowed == 5);
        CHECK(rl.allow("192.0.2.2", 1000));
        CHECK(rl.allow("192.0.2.1", 1250));    // 0.25 s later: 1.25 tokens back
        CHECK(!rl.allow("192.0.2.1", 1251));
        CHECK(rl.allow("192.0.2.1", 3000));    // idle: full again
        CHECK(rl.enter("192.0.2.9") && rl.enter("192.0.2.9") && !rl.enter("192.0.2.9"));   // 2 concurrent per address
        CHECK(rl.enter("192.0.2.8"));
        // Document cache: N requests inside the window build once; a request after the window rebuilds.
        {
            StatusDocCache cache(1500);
            int builds = 0;
            auto build = [&] { ++builds; StatusDoc d; d.state = "ready"; d.tracks = builds; return d; };
            for (int i = 0; i < 100; ++i) CHECK(cache.get(10000 + i * 10, build).tracks == 1);
            CHECK(builds == 1);
            CHECK(cache.get(11500, build).tracks == 2 && builds == 2);
            CHECK(cache.get(11600, build).tracks == 2 && builds == 2);
        }
        // HEAD on an error path: headers only.
        {
            std::string e = http_status_reply("HEAD /nope HTTP/1.1\r\nHost: x\r\n\r\n", prov, &st);
            CHECK(st == 404 && e.size() >= 4 && e.substr(e.size() - 4) == "\r\n\r\n");
            std::string g = http_status_reply("GET /nope HTTP/1.1\r\nHost: x\r\n\r\n", prov, &st);
            CHECK(g.size() > e.size());
        }
        rl.leave("192.0.2.9");
        CHECK(rl.enter("192.0.2.9"));
    }

    std::printf("unit tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
