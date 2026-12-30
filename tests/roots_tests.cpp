// SPDX-License-Identifier: Apache-2.0
// C-02: music folder auto-detection, runtime add/remove of roots, root persistence,
// confinement and the read-only guarantee.
// core-wire: the admin RPC's folder words on RootsService (RootsAdapter), end to end in-process;
// the walked base itself refused; host bases (desktop app); rescan interval 0 = off and live retime.
// Usage: fidenne-roots-tests <path of fidenne-scan-worker> [fast|big|all]
#include "common/config.hpp"
#include "common/log.hpp"
#include "common/util.hpp"
#include "core/admin_rpc.hpp"
#include "core/events.hpp"
#include "core/roots_adapter.hpp"
#include "core/settings.hpp"
#include "library/db.hpp"
#include "library/library.hpp"
#include "library/discover.hpp"
#include "library/roots.hpp"
#include "library/scanner.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <future>
#include <sys/socket.h>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <sqlite3.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace fidenne;
namespace fs = std::filesystem;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static std::string g_worker;

static std::string make_tmp() {
    const char* base = std::getenv("FIDENNE_TEST_TMP");
    std::string base_dir = base && *base ? base : "/tmp";
    std::error_code ec;
    std::string canon = fs::canonical(base_dir, ec).string();
    std::string t = (ec ? base_dir : canon) + "/fid-roots-XXXXXX";
    std::vector<char> b(t.begin(), t.end());
    b.push_back(0);
    char* d = ::mkdtemp(b.data());
    return d ? d : "";
}
static void rm_rf(const std::string& p) { std::error_code ec; fs::remove_all(p, ec); }
static void mkd(const std::string& p) { mkdirs(p, 0755); }

// 0.05 s of 16-bit stereo silence with a distinct length per file so every file differs.
static void write_wav(const std::string& path, int salt = 0) {
    mkd(path.substr(0, path.rfind('/')));
    uint32_t frames = 2205 + uint32_t(salt) * 4, data = frames * 4, riff = 36 + data;
    std::string h;
    auto le32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) h.push_back(char(v >> (8 * i))); };
    auto le16 = [&](uint16_t v) { h.push_back(char(v)); h.push_back(char(v >> 8)); };
    h += "RIFF"; le32(riff); h += "WAVEfmt "; le32(16); le16(1); le16(2); le32(44100); le32(44100 * 4); le16(4); le16(16);
    h += "data"; le32(data);
    std::ofstream f(path, std::ios::binary);
    f.write(h.data(), std::streamsize(h.size()));
    std::string z(data, '\0');
    for (size_t i = 0; i + 1 < z.size(); i += 64) z[i] = char((i * 7 + size_t(salt)) & 0x7f);
    f.write(z.data(), std::streamsize(z.size()));
}
static void touch(const std::string& path, const std::string& body = "x") {
    mkd(path.substr(0, path.rfind('/')));
    std::ofstream f(path, std::ios::binary);
    f << body;
}

static bool wait_until(const std::function<bool()>& c, int ms) {
    int64_t end = mono_ms() + ms;
    while (mono_ms() < end) { if (c()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
    return c();
}

static int64_t time_until(const std::function<bool()>& c, int max_ms) {
    const int64_t t0 = mono_ms();
    while (mono_ms() - t0 < max_ms) {
        if (c()) return mono_ms() - t0;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return c() ? mono_ms() - t0 : -1;
}

// Digest of every file's path, size, mtime and content: the AC-01 "Core never writes into the music" check.
static std::string tree_digest(const std::string& root) {
    std::vector<std::string> lines;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::string rel = fs::relative(it->path(), root).string();
        struct stat s{};
        if (::lstat(it->path().c_str(), &s) != 0) continue;
        std::string line = rel + " " + std::to_string(s.st_size) + " " + std::to_string(s.st_mtim.tv_sec) + "." + std::to_string(s.st_mtim.tv_nsec) +
                           " " + std::to_string(s.st_mode);
        if (S_ISREG(s.st_mode)) {
            auto b = read_file_bounded(it->path().string(), 1 << 26);
            if (b) line += " " + to_hex(sha256(b->data(), b->size()));
        }
        lines.push_back(line);
    }
    std::sort(lines.begin(), lines.end());
    std::string all;
    for (auto& l : lines) all += l + "\n";
    return to_hex(sha256(all));
}

struct Rig {
    std::string dir;
    Db db;
    std::mutex mu;
    std::unique_ptr<Ids> ids;
    std::unique_ptr<WorkerClient> worker;
    std::unique_ptr<ArtCache> art;
    std::unique_ptr<Scanner> scanner;
    int probe_sec_;
    explicit Rig(const std::string& d, std::vector<std::string> roots = {}, int probe_sec = 30, bool start_now = true) : dir(d), probe_sec_(probe_sec) {
        mkd(dir + "/backups");
        LibraryOpenReport rep;
        open_library_db(db, dir + "/library.db", dir + "/backups", rep);
        ids = std::make_unique<Ids>(random_bytes(32));
        worker = std::make_unique<WorkerClient>(g_worker);
        art = std::make_unique<ArtCache>(db, mu, dir + "/art", int64_t(16) << 20);
        scanner = std::make_unique<Scanner>(db, mu, *ids, *worker, *art, std::move(roots));
        if (start_now) start();
    }
    void start() { scanner->start(false, 360, probe_sec_); }
    ~Rig() { scanner.reset(); db.close(); }
    int64_t count(const std::string& sql, const std::string& arg = "") {
        std::lock_guard<std::mutex> g(mu);
        Stmt q = db.prep(sql.c_str());
        if (!arg.empty()) q.bind(1, arg);
        return q.step() ? q.i64(0) : -1;
    }
    // What the library holds; the row of a vanished file stays as `missing` (playlist_keep_tests.cpp).
    int64_t tracks() { return count("SELECT count(*) FROM tracks WHERE status<>'missing'"); }
    int64_t tracks_of(const std::string& path) { return count("SELECT count(*) FROM tracks WHERE root_id=?1 AND status<>'missing'", ids->root_id(path)); }
    bool idle() { return !scanner->scanning() && scanner->progress().phase == "idle"; }
};

#ifdef FIDENNE_TEST_HOOKS
static void test_scan_on_battery(const std::string& tmp) {
    const std::string dir = tmp + "/scan-saver", music = dir + "/music", flag = dir + "/saver";
    write_wav(music + "/first.wav", 1);
    touch(flag);
    ::setenv("FIDENNE_TEST_BATTERY_SAVER_FLAG", flag.c_str(), 1);
    Rig r(dir, {music});
    CHECK(!wait_until([&] { return r.scanner->scanning() || r.scanner->progress().passes_finished; }, 1250));
    CHECK(r.scanner->request_scan());
    CHECK(wait_until([&] { return r.idle() && r.tracks() == 1; }, 10000));
    write_wav(music + "/second.wav", 2);
    CHECK(r.scanner->request_scan(ScanTrigger::Automatic));
    CHECK(!wait_until([&] { return r.scanner->scanning() || r.tracks() > 1; }, 1250));
    fs::remove(flag);
    CHECK(wait_until([&] { return r.idle() && r.tracks() == 2; }, 10000));
    CHECK(r.scanner->progress().passes_finished == 2);
    r.scanner->stop();
    ::unsetenv("FIDENNE_TEST_BATTERY_SAVER_FLAG");
}

static void test_stop_during_hang(const std::string& tmp) {
    const std::string dir = tmp + "/stop-hang", music = dir + "/music";
    const std::string hang = music + "/stalled.wav", marker = dir + "/waiting";
    for (int i = 0; i < 3; ++i) write_wav(music + "/" + std::to_string(i) + ".wav", i);
    touch(hang, "FIDENNE-HANG-TEST");
    touch(marker, "FIDENNE-TEST-WAITING");
    ::setenv("FIDENNE_TEST_HANG_READY", marker.c_str(), 1);
    Rig r(dir, {music});
    CHECK(wait_until([&] { return r.scanner->scanning() && !fs::exists(marker); }, 10000));
    int64_t t = mono_ms();
    r.scanner->stop();
    int64_t elapsed = mono_ms() - t;
    CHECK(elapsed < 1500);
    std::printf("stop during hang: %lld ms\n", static_cast<long long>(elapsed));
    CHECK(r.count("SELECT count(*) FROM tracks WHERE status='corrupt' OR CAST(rel_path AS TEXT)='stalled.wav'") == 0);
    CHECK(r.worker->restarts() == 0 && r.worker->pid() == -1);
    std::string outcome;
    CHECK(!r.worker->probe(hang, outcome) && outcome == "cancelled");
    bool read = true;
    CHECK(r.worker->fingerprint(hang, &read) == "-" && !read);

    for (bool fingerprint : {false, true}) {
        touch(marker, "FIDENNE-TEST-WAITING");
        WorkerClient worker(g_worker);
        std::string result;
        std::thread request([&] {
            if (fingerprint) worker.fingerprint(hang, &read);
            else worker.probe(hang, result);
        });
        CHECK(wait_until([&] { return !fs::exists(marker); }, 10000));
        worker.cancel();
        request.join();
        CHECK(fingerprint ? !read : result == "cancelled");
        CHECK(worker.pid() == -1 && worker.restarts() == 0);
    }
    ::unsetenv("FIDENNE_TEST_HANG_READY");
    fs::remove(hang);
    r.scanner.reset();
    r.worker = std::make_unique<WorkerClient>(g_worker);
    r.scanner = std::make_unique<Scanner>(r.db, r.mu, *r.ids, *r.worker, *r.art, std::vector<std::string>{music});
    r.scanner->scan_all();
    CHECK(r.count("SELECT count(*) FROM tracks WHERE status='online'") == 3 && r.tracks() == 3);
}
#endif

static void test_events() {
    SessionEvents e;
    json scan = {{"topics", {"scan"}}};
    json restricted = {{"topics", {"health", "devices"}}};
    CHECK(SessionEvents::valid(true, scan));
    CHECK(!SessionEvents::valid(true, json::object()));
    CHECK(SessionEvents::valid(false, json::object()));
    CHECK(!SessionEvents::valid(false, {{"topics", json::array()}}));
    CHECK(!SessionEvents::valid(true, {{"topics", {"scan", 1}}}));
    CHECK(!SessionEvents::valid(true, {{"topics", {"other"}}}));
    CHECK(!SessionEvents::valid(true, {{"topics", {"scan"}}, {"extra", true}}));
    CHECK(!SessionEvents::valid(true, {{"topics", {"scan","scan","scan","scan","scan"}}}));
    std::vector<json> frames;
    auto send = [&](const json& j) { frames.push_back(j); return true; };
    ScanProgress p;
    p.scanning = true;
    p.phase = "walk";
    e.sample(p);
    e.offer("devices", json::object());
    CHECK(e.drain(0, send) && frames.empty());
    CHECK(e.change(true, scan, false) && e.change(true, scan, false));
    CHECK(!e.change(true, restricted, false) && e.topics() == scan["topics"]);
    CHECK(!e.change(true, {{"topics", {"pairing"}}}, false));
    CHECK(e.change(true, restricted, true));
    e.sample(p);
    CHECK(e.drain(0, send) && frames.size() == 1);
    for (int i = 1; i <= 100; ++i) { p.files_seen = i; e.sample(p); }
    e.offer("health", {{"scanning", true}});
    CHECK(e.drain(499, send) && frames.size() == 2);
    CHECK(e.drain(500, send) && frames.size() == 3);
    if (frames.size() == 3) {
        CHECK(frames[0]["seq"] == 1 && frames[0]["type"] == "event" && !frames[0].contains("id"));
        CHECK(frames[1]["topic"] == "health" && frames[1]["seq"] == 2);
        CHECK(frames[2]["lost"] == 0 && frames[2]["data"]["files_seen"] == 100);
        CHECK(frames[2]["data"]["percent"].is_null() && frames[2]["data"]["phase"] == "walk");
    }
    CHECK(e.change(true, {{"topics", {"pairing"}}}, true));
    for (int i = 0; i < 40; ++i)
        e.offer(i % 2 ? "devices" : "pairing", {{"n", i}});
    frames.clear();
    for (int i = 0; i < 16; ++i) CHECK(e.drain(1000 + 500*i, send));
    CHECK(e.drain(10000, send) && frames.size() == 32);
    for (size_t i = 0; i < frames.size(); ++i) {
        CHECK(frames[i]["data"]["n"] == i + 8 && frames[i]["seq"] == i + 4);
        CHECK(frames[i]["lost"] == (i ? 0 : 8));
    }
    e.offer("devices", json::object());
    CHECK(e.change(false, restricted, false) && e.wants("scan") && !e.wants("devices"));
    CHECK(e.change(false, json::object(), false) && e.topics().empty());
    CHECK(e.drain(11000, send) && frames.size() == 32);
}

static void test_events_restrict() {
    SessionEvents e;
    CHECK(e.change(true, {{"topics", {"scan", "health", "devices", "pairing"}}}, true));
    for (int i = 0; i < 3; ++i) { e.offer("devices", {{"n", i}}); e.offer("pairing", {{"n", i}}); }
    e.offer("health", {{"scanning", false}});
    e.restrict_to_listener();
    CHECK((e.topics() == json{"health", "scan"}));
    std::vector<json> frames;
    for (int now = 0; now <= 5000; now += 500)
        CHECK(e.drain(now, [&](const json& j) { frames.push_back(j); return true; }));
    CHECK(frames.size() == 1 && frames[0]["topic"] == "health" && frames[0]["seq"] == 1);
}

static void test_events_demotion() {
    const json mixed = {{"topics", {"scan", "devices"}}};
    SessionEvents e;
    bool checked = false;
    CHECK(!e.change_checked(true, mixed, false, [&] { checked = true; return true; }));
    CHECK(!checked && e.topics().empty());
    CHECK(!e.change_checked(true, mixed, true, [&] {
        e.offer("scan", {{"n", 1}});
        e.offer("devices", {{"n", 2}});
        return false;
    }));
    CHECK(e.topics().empty() && !e.next(0));
    CHECK(e.change_checked(true, mixed, true, [] { return true; }));
    e.offer("scan", {{"n", 3}});
    e.offer("devices", {{"n", 4}});
    CHECK(!e.change_checked(true, {{"topics", {"scan", "health", "pairing"}}}, true, [&] {
        e.offer("health", {{"n", 5}});
        e.offer("pairing", {{"n", 6}});
        e.restrict_to_listener();  // concurrent role-change side already ran
        return false;
    }));
    CHECK(e.topics() == json{"scan"});
    auto f = e.next(0);
    CHECK(f && (*f)["topic"] == "scan" && (*f)["data"]["n"] == 3 && (*f)["seq"] == 1);
    CHECK(!e.next(500));
    CHECK(e.change(true, {{"topics", {"health"}}}, false));
    e.offer("health", {{"n", 7}});
    CHECK(!e.change_checked(true, {{"topics", {"health", "pairing"}}}, true, [] { return false; }));
    CHECK((e.topics() == json{"health", "scan"}));
    f = e.next(1000);
    CHECK(f && (*f)["topic"] == "health" && (*f)["data"]["n"] == 7 && (*f)["seq"] == 2);
    CHECK(!e.next(1500));
}

static void test_events_presence() {
    DevicePresence presence;
    SessionEvents observer;
    CHECK(observer.change(true, {{"topics", {"devices"}}}, true));
    auto publish = [&](const json& data) { observer.offer("devices", data); };
    auto update = [&](bool live) { presence.update("d", [=] { return live; }, publish); };
    int64_t now = 0;
    auto expect = [&](const char* change) {
        auto f = observer.next(now += 500);
        CHECK(f && (*f)["data"]["device_id"] == "d" && (*f)["data"]["change"] == change);
    };
    update(true);
    update(true);
    update(true);  // one of two sessions ends, the other is live
    expect("online");
    CHECK(!observer.next(now += 500));
    update(false);
    expect("offline");
    update(true);
    update(true);
    // Revoke or listener loss already marked both closed. Neither removal sees a live peer.
    std::thread a(update, false), b(update, false);
    a.join();
    b.join();
    update(false);  // repeated cleanup
    expect("online");
    expect("offline");
    CHECK(!observer.next(now += 500));

    update(true);
    update(true);  // replacement registered before closed session cleanup
    update(true);  // cleanup sees the replacement
    expect("online");
    CHECK(!observer.next(now += 500));
    // Stall the offline enqueue while a replacement tries to register.
    std::promise<void> publishing, reconnecting, registered;
    auto attempting = reconnecting.get_future();
    auto registration = registered.get_future();
    bool overtook = false;
    std::thread ending([&] {
        presence.update("d", [] { return false; }, [&](const json& data) {
            publishing.set_value();
            attempting.wait();
            overtook = registration.wait_for(std::chrono::milliseconds(50)) == std::future_status::ready;
            publish(data);
        });
    });
    publishing.get_future().wait();
    reconnecting.set_value();
    presence.update("d", [&] { registered.set_value(); return true; }, publish);
    ending.join();
    CHECK(!overtook);
    expect("offline");
    expect("online");
    CHECK(!observer.next(now += 500));
}

static void test_events_threads() {
    SessionEvents e;
    CHECK(e.change(true, {{"topics", {"devices"}}}, true));
    std::atomic<int> done{0};
    std::vector<std::thread> writers;
    for (int t = 0; t < 4; ++t)
        writers.emplace_back([&] {
            for (int i = 0; i < 10000; ++i) e.offer("devices", {{"n", i}});
            ++done;
        });
    uint64_t received = 0, lost = 0;
    bool in_order = true;
    int64_t now = 0;
    for (;;) {
        bool finished = done == 4;
        auto f = e.next(now += 500);
        if (!f) { if (finished) break; continue; }
        in_order = in_order && (*f)["seq"] == ++received;
        lost += (*f)["lost"].get<uint64_t>();
    }
    for (auto& w : writers) w.join();
    CHECK(in_order && received + lost == 40000);
    int left = 0;
    for (int i = 0; i < 40; ++i) e.offer("devices", json::object());
    while (e.next(now += 500)) ++left;
    CHECK(left == 32);   // never more than 32 waiting
}

static void test_slow_event_reader(const std::string& tmp) {
    std::string music = tmp + "/event-music";
    mkd(music);
    write_wav(music + "/a.wav", 1);
    Rig rig(tmp + "/event-db", {music}, 30, false);
    SessionEvents slow, fast;
    for (auto* e : {&slow, &fast}) {
        e->change(true, {{"topics", {"scan"}}}, false);
        e->sample(rig.scanner->progress());
    }
    rig.scanner->scan_all();
    CHECK(fast.poll(*rig.scanner, 0, [](const json&) { return true; }));

    int fd[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fd);
    CHECK(rc == 0);
    if (rc != 0) return;
    char pad[4096] = {};
    while (::send(fd[0], pad, sizeof pad, MSG_DONTWAIT) > 0) {}
    CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
    std::promise<void> writing;
    auto started = writing.get_future();
    auto writer = std::async(std::launch::async, [&] {
        return slow.poll(*rig.scanner, 0, [&](const json& frame) {
            auto bytes = frame.dump();
            writing.set_value();
            return ::send(fd[0], bytes.data(), bytes.size(), MSG_NOSIGNAL) > 0;
        });
    });
    CHECK(started.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(writer.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    write_wav(music + "/b.wav", 2);
    rig.start();
    json received;
    bool delivered = wait_until([&] {
        fast.poll(*rig.scanner, mono_ms(), [&](const json& j) { received = j; return true; });
        return !received.empty() && received["data"]["phase"] == "done" && received["data"]["files_done"] == 2;
    }, 15000);
    CHECK(delivered && rig.idle() && rig.tracks() == 2);
    CHECK(writer.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
    ::shutdown(fd[0], SHUT_RDWR);
    CHECK(!writer.get());
    ::close(fd[0]);
    ::close(fd[1]);
}

static int64_t read_hwm_kb() {
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line))
        if (line.compare(0, 6, "VmHWM:") == 0) return std::atoll(line.c_str() + 6);
    return -1;
}
// Resets the process peak-RSS counter (Linux), then returns the current peak. -1 when not possible.
static int64_t reset_and_read_hwm_kb() {
    std::ofstream f("/proc/self/clear_refs");
    if (!f) return -1;
    f << "5";
    f.flush();
    return f ? read_hwm_kb() : -1;
}
static std::string slurp(const std::string& p) {
    auto b = read_file_bounded(p, 1 << 20);
    return b ? std::string(b->begin(), b->end()) : std::string("<none>");
}
static bool exists(const std::string& p) { return ::access(p.c_str(), F_OK) == 0; }
static int thread_count() {
    int n = 0;
    if (DIR* d = ::opendir("/proc/self/task")) {
        while (dirent* e = ::readdir(d)) if (e->d_name[0] != '.') ++n;
        ::closedir(d);
    }
    return n;
}

static const char* kEnv[] = {"FIDENNE_MUSIC_ROOTS", "FIDENNE_SERVE_ENABLED", "FIDENNE_HOST_TYPE", "FIDENNE_CONFIG_DIR", "FIDENNE_PORT"};
static void clear_env() { for (auto k : kEnv) ::unsetenv(k); }
static Config env_cfg() { std::vector<std::string> w; return Config::from_env(&w); }

static const DiscoverCandidate* find_cand(const DiscoverResult& r, const std::string& label) {
    for (const auto& c : r.candidates) if (c.label == label) return &c;
    return nullptr;
}

// ---------------------------------------------------------------------------------------------
static void test_names() {
    CHECK(music_name_match("music") == 2 && music_name_match("Music") == 2 && music_name_match("MUSIC") == 2);
    CHECK(music_name_match("My Music") == 2);
    CHECK(music_name_match("음악") == 2);
    CHECK(music_name_match("ミュージック") == 2);
    CHECK(music_name_match("hi-res") == 2 && music_name_match("FLAC") == 2);
    CHECK(music_name_match("Hi-Res Albums") == 1 && music_name_match("music_flac_2024") == 1 && music_name_match("내 음악 폴더") == 1);
    // macOS hands out NFD Hangul: U+110B U+1173 U+11B7 U+110B U+1161 U+11A8
    CHECK(music_name_match("\xe1\x84\x8b\xe1\x85\xb3\xe1\x86\xb7\xe1\x84\x8b\xe1\x85\xa1\xe1\x86\xa8") == 2);
    CHECK(music_name_match("Photo") == 0 && music_name_match("docker") == 0 && music_name_match("video") == 0 && music_name_match("") == 0);
    for (const char* n : {"@eaDir", "#recycle", "#snapshot", ".snapshot", ".snapshots", "@Recycle", "@Recently-Snapshot", "$RECYCLE.BIN",
                          "System Volume Information", ".@__thumb", ".Trashes", "@sharesnap"})
        CHECK(is_nas_system_dir(n));
    // names a real album can carry are never skipped inside a root
    for (const char* n : {"Music", "@Artist", "#1 Hits", "snapshot photos", "recycle", "Albums", "Recycled", "Recycler", "RECYCLED", "Temporary Items",
                          "Network Trash Folder", "lost+found", "Backups.backupdb", "@tmp", "@img"})
        CHECK(!is_nas_system_dir(n));
    for (const char* n : {"lost+found", "Network Trash Folder", "Temporary Items", "@eaDir", ".x"}) CHECK(is_discovery_skip_dir(n));
    CHECK(!is_discovery_skip_dir("Recycled") && !is_discovery_skip_dir("Music"));
}

static void make_nas_fixture(const std::string& nas, const std::string& outside) {
    write_wav(nas + "/volume1/music/Artist A/Album 1/01.wav", 1);
    write_wav(nas + "/volume1/music/Artist A/Album 1/02.wav", 2);
    write_wav(nas + "/volume1/music/Artist A/Album 1/03.wav", 3);
    write_wav(nas + "/volume1/music/Artist B/04.wav", 4);
    // NAS system folders inside the library and next to it, with audio files that must be ignored
    write_wav(nas + "/volume1/music/@eaDir/th.wav", 5);
    write_wav(nas + "/volume1/music/#recycle/deleted.wav", 6);
    write_wav(nas + "/volume1/music/.snapshot/s.wav", 7);
    write_wav(nas + "/volume1/music/.hidden.wav", 8);
    touch(nas + "/volume1/Photo/2024/pic1.jpg");
    touch(nas + "/volume1/Photo/2024/pic2.jpg");
    touch(nas + "/volume1/docker/compose/compose.yml");
    write_wav(nas + "/volume1/@eaDir/music/x.wav", 9);       // a "music" folder inside a system folder
    write_wav(nas + "/volume1/#recycle/Music/y.wav", 10);
    write_wav(nas + "/volume1/.snapshot/music/z.wav", 11);
    // symlinks that lead out of the base
    write_wav(outside + "/music/out.wav", 12);
    ::symlink((outside + "/music").c_str(), (nas + "/volume1/Music-link").c_str());
    ::symlink((outside + "/music").c_str(), (nas + "/volume1/music/escape").c_str());
}

static void test_discovery(const std::string& tmp) {
    std::string nas = tmp + "/d1/nas", outside = tmp + "/d1/outside";
    make_nas_fixture(nas, outside);
    DiscoverOptions o;
    o.bases = {nas};
    DiscoverResult r = discover_music_folders(o);
    CHECK(r.candidates.size() == 1);
    const DiscoverCandidate* m = find_cand(r, "music");
    CHECK(m && m->strong && m->readable && m->path == nas + "/volume1/music");
    CHECK(m && m->audio_sampled == 4 && m->sample_complete);   // exactly the 4 real tracks: system dirs and the escape link not counted
    CHECK(!find_cand(r, "Music-link") && !find_cand(r, "Photo") && !find_cand(r, "docker") && !find_cand(r, "@eaDir") && !find_cand(r, "Music"));
    CHECK(!r.truncated && r.dirs_visited > 0 && r.dirs_visited <= 2000 && r.elapsed_ms < 10000);
    CHECK(r.unreadable.empty());

    // An unnamed folder that is mostly audio is a strong candidate too; a weak name alone is not.
    std::string n2 = tmp + "/d2/mnt";
    for (int i = 0; i < 4; ++i) write_wav(n2 + "/disk1/Collection/t" + std::to_string(i) + ".wav", 20 + i);
    touch(n2 + "/disk1/Collection/cover.jpg");
    mkd(n2 + "/disk1/my music stuff");                          // contains a music word, no audio: weak
    for (int i = 0; i < 3; ++i) touch(n2 + "/disk1/Docs/f" + std::to_string(i) + ".pdf");
    DiscoverOptions o2;
    o2.bases = {n2};
    DiscoverResult r2 = discover_music_folders(o2);
    const DiscoverCandidate* c = find_cand(r2, "Collection");
    CHECK(c && c->strong && c->audio_sampled == 4);
    const DiscoverCandidate* w = find_cand(r2, "my music stuff");
    CHECK(w && !w->strong && w->score == 3);
    CHECK(!find_cand(r2, "Docs") && !find_cand(r2, "disk1"));
    CHECK(r2.candidates.size() == 2 && r2.candidates[0].label == "Collection");   // best first

    // A "direct" folder (~/Music style) is a candidate itself.
    std::string home = tmp + "/d3/home/kim/Music";
    write_wav(home + "/a.wav", 30);
    DiscoverOptions o3;
    o3.direct = {home, tmp + "/d3/nowhere/Music"};
    DiscoverResult r3 = discover_music_folders(o3);
    CHECK(r3.candidates.size() == 1 && r3.candidates[0].path == home && r3.candidates[0].strong);
    CHECK(r3.unreadable.empty());   // a missing folder is not "unreadable"

    // Depth bound: a music folder 4 levels below the base is not looked for.
    std::string n4 = tmp + "/d4/nas";
    write_wav(n4 + "/a/b/c/music/t.wav", 40);
    DiscoverOptions o4;
    o4.bases = {n4};
    CHECK(discover_music_folders(o4).candidates.empty());
    write_wav(n4 + "/a/b/music/t.wav", 41);                      // depth 3: found
    CHECK(discover_music_folders(o4).candidates.size() == 1);
}

static void test_unreadable(const std::string& tmp) {
    if (::geteuid() == 0) { std::printf("SKIP unreadable-dir test (running as root: permissions are not enforced)\n"); return; }
    std::string nas = tmp + "/u1/nas";
    write_wav(nas + "/vol/music/a.wav", 50);
    mkd(nas + "/vol/Music2/inner");
    write_wav(nas + "/vol/Lossless/a.wav", 51);
    ::chmod((nas + "/vol/Music2").c_str(), 0000);
    ::chmod((nas + "/vol/Lossless").c_str(), 0000);
    DiscoverOptions o;
    o.bases = {nas};
    DiscoverResult r = discover_music_folders(o);
    ::chmod((nas + "/vol/Music2").c_str(), 0755);
    ::chmod((nas + "/vol/Lossless").c_str(), 0755);
    const DiscoverCandidate* l = find_cand(r, "Lossless");
    CHECK(l && !l->readable && l->strong);                      // reported, not fatal; the caller must not auto-add it
    CHECK(find_cand(r, "music") && find_cand(r, "music")->readable);
    bool saw = false;
    for (const auto& u : r.unreadable) saw = saw || (u.path == nas + "/vol/Lossless" && u.reason == "permission_denied");
    CHECK(saw && r.unreadable.size() == 2);
}

static void test_big_tree(const std::string& tmp) {
    std::string nas = tmp + "/big/nas";
    const int kFlat = 70000;   // Photo: one flat folder; w0..w7/x0..x127/y0..y129 below: the "wide" shape that costs memory
    int64_t t0 = mono_ms();
    write_wav(nas + "/volume1/music/Artist/Album/01.wav", 60);
    write_wav(nas + "/volume1/music/Artist/Album/02.wav", 61);
    write_wav(nas + "/volume1/music/Artist/Album/03.wav", 62);
    mkd(nas + "/volume1/Photo");
    for (int i = 0; i < kFlat; ++i) ::mkdir((nas + "/volume1/Photo/p" + std::to_string(i)).c_str(), 0755);
    mkd(nas + "/volume1/docker");
    for (int a = 0; a < 8; ++a) {
        std::string d = nas + "/w" + std::to_string(a);
        ::mkdir(d.c_str(), 0755);
        for (int b = 0; b < 128; ++b) {
            std::string e = d + "/x" + std::to_string(b);
            ::mkdir(e.c_str(), 0755);
            for (int c = 0; c < 130; ++c) ::mkdir((e + "/y" + std::to_string(c)).c_str(), 0755);
        }
    }
    mkd(nas + "/volume1/@eaDir/x");
    int64_t gen_ms = mono_ms() - t0;
    int64_t dirs = 0;
    for (auto it = fs::recursive_directory_iterator(nas); it != fs::recursive_directory_iterator(); ++it) dirs += it->is_directory();
    std::printf("big tree: %lld directories generated in %lld ms\n", (long long)dirs, (long long)gen_ms);
    CHECK(dirs >= 200000);

    DiscoverOptions o;
    o.bases = {nas};
    int64_t hwm0 = reset_and_read_hwm_kb();
    DiscoverResult r = discover_music_folders(o);   // default bounds: depth 3, 2,000 dirs, 10 s
    int64_t hwm1 = read_hwm_kb();
    if (hwm0 >= 0 && hwm1 >= 0) {
        std::printf("wide tree pass: peak RSS %lld KiB -> %lld KiB (+%lld KiB), nodes=%lld\n", (long long)hwm0, (long long)hwm1,
                    (long long)(hwm1 - hwm0), (long long)r.nodes);
        CHECK(hwm1 - hwm0 < 24 * 1024);   // the review measured +67 MiB before the node cap
    }
    CHECK(r.nodes <= o.max_nodes);
    std::printf("big tree pass: dirs_visited=%lld elapsed=%lld ms truncated_by='%s'\n", (long long)r.dirs_visited, (long long)r.elapsed_ms,
                r.truncated_by.c_str());
    CHECK(r.dirs_visited <= 2000 && r.dirs_visited > 0);
    CHECK(r.elapsed_ms <= 10000);
    const DiscoverCandidate* m = find_cand(r, "music");
    CHECK(m && m->strong && m->audio_sampled == 3);
    CHECK(r.candidates.size() == 1);

    DiscoverOptions few = o;
    few.max_dirs = 5;
    DiscoverResult rf = discover_music_folders(few);
    CHECK(rf.dirs_visited <= 5 && rf.truncated && rf.truncated_by == "dirs");

    DiscoverOptions quick = o;
    quick.max_ms = 1;
    DiscoverResult rq = discover_music_folders(quick);
    CHECK(rq.truncated && rq.truncated_by == "time" && rq.elapsed_ms < 5000);

    std::atomic<bool> cancel{true};
    DiscoverResult rc = discover_music_folders(o, &cancel);
    CHECK(rc.truncated && rc.truncated_by == "cancelled");
    rm_rf(tmp + "/big");
}

// ---------------------------------------------------------------------------------------------
static void test_service(const std::string& tmp) {
    std::string root = tmp + "/s1", nas = root + "/nas", outside = root + "/outside";
    make_nas_fixture(nas, outside);
    std::string music = nas + "/volume1/music";
    std::string digest0 = tree_digest(nas), digest_out0 = tree_digest(outside);

    Config cfg = env_cfg();
    cfg.config_dir = root + "/config";
    mkd(cfg.config_dir);
    SettingsStore settings(cfg.settings_json(), cfg);
    settings.load();
    CHECK(!settings.roots_locked());
    CHECK(RootsService::initial_roots(settings).empty());

    Rig rig(root + "/rig");
    RootsOptions ro;
    ro.discover.bases = {nas};
    ro.allowed_bases = {nas};
    RootsService svc(*rig.scanner, *rig.ids, settings, ro);
    CHECK(!svc.locked() && svc.list().empty());

    // --- first run: one strong candidate is added without asking, scanned at once ---
    CHECK(svc.start_detection());
    CHECK(wait_until([&] { auto d = svc.discovery(); return !d.detecting && d.detected_ms > 0; }, 15000));
    DiscoveryStatus d = svc.discovery();
    CHECK(d.candidates.size() == 1 && d.candidates[0].label == "music" && d.candidates[0].state == "added" && d.candidates[0].strong);
    CHECK(d.candidates[0].est_tracks == 4 && d.candidates[0].id == rig.ids->root_id(music));
    CHECK(d.auto_added.size() == 1 && d.auto_added[0] == rig.ids->root_id(music));
    CHECK(wait_until([&] { return rig.tracks_of(music) == 4 && rig.idle(); }, 20000));
    auto roots = svc.list();
    CHECK(roots.size() == 1 && roots[0].path == music && roots[0].origin == "auto" && !roots[0].locked && roots[0].tracks == 4);
    CHECK(roots[0].state == "online" && roots[0].root_id == rig.ids->root_id(music) && roots[0].last_scan_ms > 0);
    CHECK(rig.tracks() == 4);   // @eaDir / #recycle / .snapshot / hidden / the escape link: none indexed
    ScanProgress p = rig.scanner->progress();
    CHECK(!p.scanning && p.phase == "idle" && p.root_id.empty() && p.finished_ms >= p.started_ms && p.started_ms > 0);
    CHECK(p.files_seen == 4 && p.files_done == 4 && p.errors == 0 && p.roots_total == 1 && p.roots_done == 1);
    {   // persisted through the settings store: atomic file, 0600, origin recorded
        auto b = read_file_bounded(cfg.settings_json(), 1 << 16);
        std::string txt = b ? std::string(b->begin(), b->end()) : "";
        CHECK(txt.find("\"music_roots\"") != std::string::npos && txt.find("\"auto\"") != std::string::npos && txt.find(music) != std::string::npos);
        struct stat s{};
        CHECK(::stat(cfg.settings_json().c_str(), &s) == 0 && (s.st_mode & 0777) == 0600);
    }
    // AC-01: nothing in the music tree (nor outside it) was written
    CHECK(tree_digest(nas) == digest0 && tree_digest(outside) == digest_out0);

    // a restart finds the root again from the file alone
    {
        SettingsStore again(cfg.settings_json(), cfg);
        again.load();
        auto init = RootsService::initial_roots(again);
        CHECK(init.size() == 1 && init[0] == music);
        RootsState st = again.load_roots();
        CHECK(st.configured && st.roots.size() == 1 && st.roots[0].origin == "auto");
    }

    // --- add at runtime (no restart) ---
    std::string classical = nas + "/volume2/Classical";
    write_wav(classical + "/01.wav", 70);
    write_wav(classical + "/Sub/02.wav", 71);
    std::string digest1 = tree_digest(nas);
    std::string rid;
    CHECK(svc.add(classical, true, &rid) == RootResult::Ok && rid == rig.ids->root_id(classical));
    CHECK(wait_until([&] { return rig.tracks_of(classical) == 2 && rig.idle(); }, 20000));
    CHECK(rig.tracks() == 6);
    CHECK(svc.list().size() == 2 && svc.list()[1].origin == "user");
    // refusals
    CHECK(svc.add(classical) == RootResult::Exists);
    CHECK(svc.add(classical + "/") == RootResult::Exists);
    CHECK(svc.add(classical + "/Sub") == RootResult::Overlaps);
    CHECK(svc.add(nas + "/volume2") == RootResult::Overlaps);
    CHECK(svc.add(nas + "/volume2/nope") == RootResult::NotFound);
    CHECK(svc.add("relative/path") == RootResult::NotFound);
    CHECK(svc.add("") == RootResult::NotFound);
    CHECK(svc.add(classical + "/01.wav") == RootResult::NotFound);   // a file
    CHECK(svc.add(outside + "/music") == RootResult::OutsideBase);
    CHECK(svc.add(nas + "/volume1/Music-link") == RootResult::OutsideBase);   // a link inside the base that leads out
    CHECK(svc.add(nas + "/volume1/music/escape") == RootResult::OutsideBase);
    CHECK(svc.add(nas + "/volume2/../../outside/music") == RootResult::OutsideBase);   // dot-dot out of the base
    CHECK(svc.add("/") == RootResult::OutsideBase);
    CHECK(svc.list().size() == 2);
    CHECK(svc.add(outside + "/music", false) == RootResult::Ok);   // the CLI (shell = admin) may; then remove again
    CHECK(svc.remove(rig.ids->root_id(outside + "/music")) == RootResult::Ok);
    CHECK(wait_until([&] { return rig.idle(); }, 20000));

    // --- remove at runtime: the tracks leave the index, the files stay ---
    int64_t removed = -1;
    CHECK(svc.remove("0000000000000000000000000x", &removed) == RootResult::NotFound);
    CHECK(svc.remove(rig.ids->root_id(music), &removed) == RootResult::Ok && removed == 4);
    CHECK(rig.tracks_of(music) == 0 && rig.tracks() == 2);
    CHECK(rig.count("SELECT count(*) FROM library_roots WHERE root_id=?1", rig.ids->root_id(music)) == 0);
    CHECK(svc.list().size() == 1 && svc.list()[0].path == classical);
    CHECK(fs::exists(music + "/Artist A/Album 1/01.wav"));
    {
        RootsState st = settings.load_roots();
        CHECK(st.configured && st.roots.size() == 1 && st.roots[0].path == classical && st.dismissed.size() == 1 && st.dismissed[0] == music);
    }
    // an auto root the user removed is never added again, also after a restart and a new detection pass
    {
        SettingsStore again(cfg.settings_json(), cfg);
        again.load();
        Rig rig2(root + "/rig2", RootsService::initial_roots(again));
        RootsService svc2(*rig2.scanner, *rig2.ids, again, ro);
        CHECK(svc2.start_detection());
        CHECK(wait_until([&] { auto dd = svc2.discovery(); return !dd.detecting && dd.detected_ms > 0; }, 15000));
        DiscoveryStatus d2 = svc2.discovery();
        CHECK(d2.auto_added.empty() && svc2.list().size() == 1);
        bool dismissed = false;
        for (auto& c : d2.candidates) dismissed = dismissed || (c.label == "music" && c.state == "dismissed");
        CHECK(dismissed);
        CHECK(wait_until([&] { return rig2.tracks_of(classical) == 2 && rig2.idle(); }, 20000));
        // the user may still add it by hand; it then leaves the dismissed list
        CHECK(svc2.add(music) == RootResult::Ok);
        CHECK(wait_until([&] { return rig2.tracks_of(music) == 4 && rig2.idle(); }, 20000));
        CHECK(again.load_roots().dismissed.empty());
        // the removal is not a scan of one root only: the other root's tracks stay
        CHECK(svc2.remove(rig2.ids->root_id(music)) == RootResult::Ok && rig2.tracks() == 2);
    }
    CHECK(tree_digest(nas) == digest1 && tree_digest(outside) == digest_out0);   // add/remove/scan/re-scan: still read-only
    rm_rf(root);
}

// A root removed while its scan is running: nothing of it may be left or come back.
static void test_remove_during_scan(const std::string& tmp) {
    std::string root = tmp + "/s2", nas = root + "/nas";
    std::string big = nas + "/v/Big";
    for (int i = 0; i < 600; ++i) write_wav(big + "/Album " + std::to_string(i % 10) + "/t" + std::to_string(i) + ".wav", 100 + i);
    std::string small = nas + "/v/Small";
    write_wav(small + "/a.wav", 90);

    Config cfg = env_cfg();
    cfg.config_dir = root + "/config";
    mkd(cfg.config_dir);
    SettingsStore settings(cfg.settings_json(), cfg);
    settings.load();
    Rig rig(root + "/rig");
    RootsOptions ro;
    ro.discover.bases = {nas};
    ro.allowed_bases = {nas};
    ro.auto_add = false;
    RootsService svc(*rig.scanner, *rig.ids, settings, ro);
    CHECK(svc.add(small) == RootResult::Ok);
    CHECK(svc.add(big) == RootResult::Ok);
    ScanProgress p;
    // the snapshot must be the big root in its walk phase (the small root's pass may still be in its index step)
    CHECK(wait_until([&] { p = rig.scanner->progress(); return p.scanning && p.root_id == rig.ids->root_id(big) && p.phase == "walk" && p.files_seen > 0; }, 15000));
    CHECK(p.scanning && p.phase == "walk" && p.root_id == rig.ids->root_id(big) && p.roots_total >= 1 && p.started_ms > 0 && p.finished_ms == 0);
    int64_t removed = -1;
    CHECK(svc.remove(rig.ids->root_id(big), &removed) == RootResult::Ok);
    CHECK(rig.tracks_of(big) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));   // a resurrected row would show up by now
    CHECK(wait_until([&] { return rig.idle(); }, 20000));
    CHECK(rig.tracks_of(big) == 0 && rig.tracks_of(small) == 1 && rig.tracks() == 1);
    CHECK(rig.count("SELECT count(*) FROM library_roots WHERE root_id=?1", rig.ids->root_id(big)) == 0);
    CHECK(svc.list().size() == 1);

    // limit: 32 roots at most
    for (int i = 0; i < kMaxRoots - 1; ++i) {
        std::string d = nas + "/lim/d" + std::to_string(i);
        mkd(d);
        CHECK(svc.add(d) == RootResult::Ok);
    }
    CHECK(svc.list().size() == size_t(kMaxRoots));
    mkd(nas + "/lim/extra");
    CHECK(svc.add(nas + "/lim/extra") == RootResult::Limit);
    CHECK(svc.list().size() == size_t(kMaxRoots));
    rm_rf(root);
}

// A folder inside a root that cannot be opened is counted and skipped; its tracks stay in the index.
static void test_unreadable_inside_root(const std::string& tmp) {
    if (::geteuid() == 0) { std::printf("SKIP unreadable-inside-root test (running as root)\n"); return; }
    std::string root = tmp + "/s6", nas = root + "/nas", lib = nas + "/v/Lib";
    write_wav(lib + "/open/a.wav", 110);
    write_wav(lib + "/open/b.wav", 111);
    write_wav(lib + "/locked/c.wav", 112);
    write_wav(lib + "/locked/d.wav", 113);
    Config cfg = env_cfg();
    cfg.config_dir = root + "/config";
    mkd(cfg.config_dir);
    SettingsStore settings(cfg.settings_json(), cfg);
    settings.load();
    Rig rig(root + "/rig");
    RootsOptions ro;
    ro.discover.bases = {nas};
    ro.allowed_bases = {nas};
    ro.auto_add = false;
    RootsService svc(*rig.scanner, *rig.ids, settings, ro);
    CHECK(svc.add(lib) == RootResult::Ok);
    CHECK(wait_until([&] { return rig.tracks_of(lib) == 4 && rig.idle(); }, 20000));
    CHECK(rig.scanner->progress().dirs_unreadable == 0);
    ::chmod((lib + "/locked").c_str(), 0000);
    int64_t before = rig.scanner->progress().passes_finished;
    write_wav(lib + "/open/e.wav", 114);                           // a changed folder, so the pass has something to do
    CHECK(rig.scanner->request_scan());
    CHECK(wait_until([&] { return rig.idle() && rig.scanner->progress().passes_finished > before; }, 20000));
    ScanProgress p = rig.scanner->progress();
    ::chmod((lib + "/locked").c_str(), 0755);
    CHECK(p.dirs_unreadable == 1 && p.errors == 0);
    CHECK(rig.tracks_of(lib) == 5);                                // 3 in open/, and the 2 under locked/ were kept
    CHECK(svc.list()[0].state == "online" && svc.list()[0].tracks == 5);
    rm_rf(root);
}

static void test_first_run_rules(const std::string& tmp) {
    std::string root = tmp + "/s3", nas = root + "/nas";
    write_wav(nas + "/volume1/music/a.wav", 80);
    write_wav(nas + "/volume2/Music/b.wav", 81);          // a second strong candidate: ambiguous, nothing is added
    Config cfg = env_cfg();
    cfg.config_dir = root + "/config";
    mkd(cfg.config_dir);
    SettingsStore settings(cfg.settings_json(), cfg);
    settings.load();
    Rig rig(root + "/rig");
    RootsOptions ro;
    ro.discover.bases = {nas};
    ro.allowed_bases = {nas};
    {
        RootsService svc(*rig.scanner, *rig.ids, settings, ro);
        svc.start_detection();
        CHECK(wait_until([&] { return svc.discovery().detected_ms > 0; }, 15000));
        DiscoveryStatus d = svc.discovery();
        CHECK(d.candidates.size() == 2 && d.auto_added.empty() && svc.list().empty());
        for (auto& c : d.candidates) CHECK(c.state == "suggested" && c.strong);
        CHECK(!settings.load_roots().configured);                 // still "first run": the next start looks again
        // one of the suggestions can be taken from the candidate list
        CHECK(svc.add(d.candidates[0].path) == RootResult::Ok);
        CHECK(settings.load_roots().configured && settings.load_roots().roots[0].origin == "user");
    }
    // desktop-app host: suggestions only, never added by itself
    {
        std::string c2 = root + "/config2";
        mkd(c2);
        Config cfg2 = env_cfg();
        cfg2.config_dir = c2;
        SettingsStore s2(cfg2.settings_json(), cfg2);
        s2.load();
        Rig rig2(root + "/rig2");
        RootsOptions app = ro;
        app.auto_add = false;
        RootsService svc(*rig2.scanner, *rig2.ids, s2, app);
        svc.start_detection();
        CHECK(wait_until([&] { return svc.discovery().detected_ms > 0; }, 15000));
        CHECK(svc.discovery().auto_added.empty() && svc.list().empty() && !s2.load_roots().configured);
    }
    // a single strong candidate that cannot be read is not added
    if (::geteuid() != 0) {
        std::string n4 = root + "/nas4";
        write_wav(n4 + "/v/music/a.wav", 82);
        ::chmod((n4 + "/v/music").c_str(), 0000);
        Config cfg4 = env_cfg();
        cfg4.config_dir = root + "/config4";
        mkd(cfg4.config_dir);
        SettingsStore s4(cfg4.settings_json(), cfg4);
        s4.load();
        Rig rig4(root + "/rig4");
        RootsOptions o4 = ro;
        o4.discover.bases = {n4};
        o4.allowed_bases = {n4};
        RootsService svc(*rig4.scanner, *rig4.ids, s4, o4);
        svc.start_detection();
        CHECK(wait_until([&] { return svc.discovery().detected_ms > 0; }, 15000));
        DiscoveryStatus d = svc.discovery();
        CHECK(d.candidates.size() == 1 && !d.candidates[0].readable && d.auto_added.empty() && svc.list().empty());
        CHECK(svc.add(n4 + "/v/music") == RootResult::Unreadable);
        ::chmod((n4 + "/v/music").c_str(), 0755);
    }
    rm_rf(root);
}

static void test_locked(const std::string& tmp) {
    std::string root = tmp + "/s4";
    std::string a = root + "/envmusic";
    write_wav(a + "/a.wav", 85);
    ::setenv("FIDENNE_MUSIC_ROOTS", (a + ":" + root + "/other").c_str(), 1);
    Config cfg = env_cfg();
    ::unsetenv("FIDENNE_MUSIC_ROOTS");
    CHECK(cfg.music_roots.size() == 2);
    CHECK(std::find(cfg.env_locked.begin(), cfg.env_locked.end(), "music_roots") != cfg.env_locked.end());
    cfg.config_dir = root + "/config";
    mkd(cfg.config_dir);
    SettingsStore settings(cfg.settings_json(), cfg);
    settings.load();
    CHECK(settings.roots_locked());
    auto init = RootsService::initial_roots(settings);
    CHECK(init.size() == 2 && init[0] == a);
    CHECK(!settings.save_roots(RootsState{}));
    Rig rig(root + "/rig", init);
    RootsOptions ro;
    ro.discover.bases = {root};
    ro.allowed_bases = {root};
    RootsService svc(*rig.scanner, *rig.ids, settings, ro);
    CHECK(svc.locked());
    CHECK(wait_until([&] { return rig.tracks_of(a) == 1 && rig.idle(); }, 20000));
    auto l = svc.list();
    CHECK(l.size() == 2 && l[0].origin == "env" && l[0].locked && l[1].locked);
    mkd(root + "/new");
    CHECK(svc.add(root + "/new") == RootResult::Locked);
    CHECK(svc.add(root + "/new", false) == RootResult::Locked);
    CHECK(svc.remove(rig.ids->root_id(a)) == RootResult::Locked);
    CHECK(rig.tracks_of(a) == 1 && svc.list().size() == 2);
    CHECK(!fs::exists(cfg.settings_json()));                      // a locked Core never writes settings.json for roots
    // the env root that is not there is offline, not fatal
    CHECK(wait_until([&] { for (auto& r : svc.list()) if (r.path == root + "/other") return r.state == "offline"; return false; }, 20000));
    rm_rf(root);
}

static void test_settings_roots(const std::string& tmp) {
    std::string root = tmp + "/s5";
    mkd(root);
    std::string path = root + "/settings.json";
    Config cfg = env_cfg();
    auto spit = [&](const std::string& s) { write_file_atomic(path, reinterpret_cast<const uint8_t*>(s.data()), s.size(), 0600); };
    {   // hand-edited file: plain strings are user roots; other settings survive a roots save
        spit("{\"version\":1,\"port\":19999,\"music_roots\":[\"/nas/volume1/music\",{\"path\":\"/srv/a\",\"origin\":\"auto\"},\"/nas/volume1/music\"],"
             "\"music_roots_dismissed\":[\"/srv/x\",7,\"rel\"]}");
        SettingsStore s(path, cfg);
        auto rep = s.load();
        RootsState st = s.load_roots();
        CHECK(st.configured && st.roots.size() == 2 && st.roots[0].origin == "user" && st.roots[1].origin == "auto");
        CHECK(st.dismissed.size() == 1 && st.dismissed[0] == "/srv/x");
        CHECK(rep.warnings.empty());
        CHECK(s.save_roots(st));
        SettingsStore again(path, cfg);
        again.load();
        CHECK(again.effective().port == 19999 && again.load_roots().roots.size() == 2);
    }
    // One bad entry (or a value that is not a list) never costs the valid roots, and first-run detection must not run
    // over them (the key is there = configured); the original file is kept as .bad.
    for (const char* bad : {"{\"music_roots\":\"nope\"}", "{\"music_roots\":[1]}", "{\"music_roots\":[\"relative\"]}",
                            "{\"music_roots\":[{\"origin\":\"auto\"}]}"}) {
        ::unlink((path + ".bad").c_str());
        spit(bad);
        SettingsStore s(path, cfg);
        auto rep = s.load();
        CHECK(s.load_roots().configured && s.load_roots().roots.empty());
        CHECK(std::find(rep.warnings.begin(), rep.warnings.end(), "settings_invalid_music_roots") != rep.warnings.end());
        CHECK(slurp(path + ".bad") == bad);
    }
    {
        ::unlink((path + ".bad").c_str());
        spit("{\"music_roots\":[\"/srv/a\",\"relative\",{\"path\":\"/srv/b\",\"origin\":\"auto\"},7,\"/srv/a\"],\"port\":19998}");
        SettingsStore s(path, cfg);
        auto rep = s.load();
        RootsState st = s.load_roots();
        CHECK(st.configured && st.roots.size() == 2 && st.roots[0].path == "/srv/a" && st.roots[1].path == "/srv/b" && st.roots[1].origin == "auto");
        CHECK(std::find(rep.warnings.begin(), rep.warnings.end(), "settings_invalid_music_roots") != rep.warnings.end());
        CHECK(exists(path + ".bad") && s.effective().port == 19998);
    }
    {   // too many roots: the first kMaxRoots are kept
        std::string j = "{\"music_roots\":[";
        for (int i = 0; i < kMaxRoots + 1; ++i) j += std::string(i ? "," : "") + "\"/r/" + std::to_string(i) + "\"";
        j += "]}";
        spit(j);
        SettingsStore s(path, cfg);
        s.load();
        CHECK(s.load_roots().configured && s.load_roots().roots.size() == size_t(kMaxRoots));
    }
    {   // an empty list is a real choice ("the user removed everything"): first-run detection must not run again
        spit("{\"music_roots\":[]}");
        SettingsStore s(path, cfg);
        s.load();
        CHECK(s.load_roots().configured && s.load_roots().roots.empty());
    }
    {   // save refuses bad input and leaves the file as it was
        SettingsStore s(path, cfg);
        s.load();
        auto bb = read_file_bounded(path, 1 << 16);
        std::string before = bb ? std::string(bb->begin(), bb->end()) : std::string("<none>");
        RootsState st;
        st.configured = true;
        st.roots.push_back({"relative", "user"});
        CHECK(!s.save_roots(st));
        for (int i = 0; i < kMaxRoots + 1; ++i) st.roots.push_back({"/ok/" + std::to_string(i), "user"});
        st.roots.erase(st.roots.begin());
        CHECK(!s.save_roots(st));
        auto b = read_file_bounded(path, 1 << 16);
        CHECK(b && std::string(b->begin(), b->end()) == before);
        CHECK(s.load_roots().roots.empty());
    }
    {   // write failure: nothing changes in memory
        SettingsStore s(root + "/no-such-dir/settings.json", cfg);
        s.load();
        RootsState st;
        st.configured = true;
        st.roots.push_back({"/a", "user"});
        CHECK(!s.save_roots(st) && !s.load_roots().configured);
    }
    rm_rf(root);
}

// A folder name settings.json cannot hold (not UTF-8, or with a control character) used to end the process in the
// strict JSON writer: at an add, and on every start when it was the only folder detection found.
static void test_unstorable_names(const std::string& tmp) {
    const std::string bad = "caf\xE9 music", line = "two\nlines music";
    std::string root = tmp + "/h1", nas = root + "/nas";
    mkd(root);
    if (::mkdir((root + "/" + bad).c_str(), 0755) != 0) { std::printf("SKIP folder names that are not UTF-8 (this file system refuses them)\n"); return; }
    CHECK(!storable_root_path(root + "/" + bad) && !storable_root_path(root + "/" + bad + "/below") && !storable_root_path("/a\x7f"));
    CHECK(!storable_root_path("/" + line) && !storable_root_path("relative") && !storable_root_path("/" + std::string(4096, 'a')));
    CHECK(storable_root_path("/nas/\xEC\x9D\x8C\xEC\x95\x85/caf\xC3\xA9") && storable_root_path("/"));

    // Detection never offers such a folder; the folder around it is offered with the music below counted.
    for (int i = 0; i < 3; ++i) write_wav(nas + "/vol/" + bad + "/t" + std::to_string(i) + ".wav", 200 + i);
    DiscoverOptions o;
    o.bases = {nas};
    DiscoverResult r = discover_music_folders(o);
    CHECK(r.candidates.size() == 1 && r.candidates[0].path == nas + "/vol" && r.candidates[0].audio_sampled == 3);
    // An album with such a name inside a music folder changes nothing for the music folder.
    std::string nas2 = root + "/nas2";
    write_wav(nas2 + "/music/" + bad + "/a.wav", 205);
    o.bases = {nas2};
    r = discover_music_folders(o);
    CHECK(r.candidates.size() == 1 && r.candidates[0].path == nas2 + "/music" && r.candidates[0].strong && r.candidates[0].audio_sampled == 1);

    // First start with nothing but such folders: nothing is added, nothing is written, and an add says why.
    std::string nas3 = root + "/nas3";
    write_wav(nas3 + "/" + bad + "/a.wav", 206);
    write_wav(nas3 + "/" + line + "/a.wav", 207);
    write_wav(nas3 + "/good/a.wav", 208);
    ::symlink((nas3 + "/" + bad).c_str(), (nas3 + "/plain-link").c_str());
    Config cfg = env_cfg();
    cfg.config_dir = root + "/config";
    mkd(cfg.config_dir);
    SettingsStore settings(cfg.settings_json(), cfg);
    settings.load();
    Rig rig(root + "/rig");
    RootsOptions ro;
    ro.discover.bases = {nas3};
    ro.allowed_bases = {nas3};
    {
        RootsService svc(*rig.scanner, *rig.ids, settings, ro);
        svc.start_detection();
        CHECK(wait_until([&] { return svc.discovery().detected_ms > 0; }, 15000));
        CHECK(svc.discovery().candidates.empty() && svc.discovery().auto_added.empty() && svc.list().empty());
        CHECK(!settings.load_roots().configured && !fs::exists(cfg.settings_json()));
        for (bool confine : {true, false})
            for (const std::string& p : {nas3 + "/" + bad, nas3 + "/" + line, nas3 + "/plain-link"})
                CHECK(svc.add(p, confine) == RootResult::Unsupported);
        CHECK(std::string(root_result_name(RootResult::Unsupported)) == "unsupported");
        CHECK(svc.list().empty() && !fs::exists(cfg.settings_json()));
        CHECK(svc.add(nas3 + "/good") == RootResult::Ok && settings.load_roots().roots.size() == 1);   // others are not affected
    }
    {   // One entry that cannot be stored never costs the rest of the list; nothing storable left: nothing is saved.
        RootsState st;
        st.configured = true;
        st.roots = {{"/srv/a", "user"}, {"/srv/" + bad, "auto"}, {"/srv/" + line, "user"}, {"/srv/b", "auto"}};
        st.dismissed = {"/srv/" + bad, "/srv/x"};
        CHECK(settings.save_roots(st));
        SettingsStore again(cfg.settings_json(), cfg);
        CHECK(again.load().warnings.empty());
        RootsState got = again.load_roots();
        CHECK(got.roots.size() == 2 && got.roots[0].path == "/srv/a" && got.roots[1].path == "/srv/b" && got.roots[1].origin == "auto");
        CHECK(got.dismissed == std::vector<std::string>{"/srv/x"} && settings.load_roots().roots.size() == 2);
        st.roots = {{"/srv/" + bad, "user"}};
        CHECK(!settings.save_roots(st) && settings.load_roots().roots.size() == 2);
    }
    rm_rf(root);
}

// A scan worker taken over by a hostile file can answer anything: a wrong type marks the file corrupt, no more.
static void test_worker_wrong_types(const std::string& tmp) {
    std::string dir = tmp + "/w1", music = dir + "/music";
    write_wav(music + "/a.wav", 210);
    int n = 0;
    for (const char* art : {"{\"hash\":5}", "{\"hash\":\"x\",\"mime\":[]}", "{\"t256\":null}", "{\"t1024\":{}}", "{\"w\":\"wide\"}", "{\"h\":1.5}", "7", "{}"}) {
        std::string reply = std::string("{\"ok\":true,\"codec\":7,\"title\":[],\"duration_ms\":\"x\",\"art\":") + art + "}";
        std::string exe = dir + "/worker" + std::to_string(n++);
        char len[24];
        std::snprintf(len, sizeof len, "\\000\\000\\%03o\\%03o", unsigned(reply.size() >> 8), unsigned(reply.size() & 255));
        touch(exe, "#!/bin/sh\nprintf '" + std::string(len) + "'\nprintf '%s' '" + reply + "'\nexec cat >/dev/null\n");
        ::chmod(exe.c_str(), 0755);
        std::string real = g_worker;
        g_worker = exe;
        {
            Rig rig(dir + "/rig" + std::to_string(n), {music});
            CHECK(wait_until([&] { return rig.tracks() == 1 && rig.idle(); }, 20000));
            bool usable = art[0] != '{' || art[1] == '}';
            CHECK(rig.count("SELECT count(*) FROM tracks WHERE status='online'") == (usable ? 1 : 0));
        }
        g_worker = real;
    }
    rm_rf(dir);
}

// Common setup for the service tests below: a service over one scanner, bases = the nas folder.
struct Svc {
    std::string root, nas;
    Config cfg;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<Rig> rig;
    std::unique_ptr<RootsService> svc;
    explicit Svc(const std::string& r, bool auto_add = false, int probe_sec = 30) : root(r), nas(r + "/nas") {
        cfg = env_cfg();
        cfg.config_dir = root + "/config";
        mkd(cfg.config_dir);
        mkd(nas);
        settings = std::make_unique<SettingsStore>(cfg.settings_json(), cfg);
        settings->load();
        rig = std::make_unique<Rig>(root + "/rig", std::vector<std::string>{}, probe_sec);
        RootsOptions ro;
        ro.discover.bases = {nas};
        ro.allowed_bases = {nas};
        ro.auto_add = auto_add;
        svc = std::make_unique<RootsService>(*rig->scanner, *rig->ids, *settings, ro);
    }
    std::string state_of(const std::string& path) {
        for (auto& r : svc->list()) if (r.path == path) return r.state;
        return "";
    }
    // Starts a pass and waits until it has ended.
    bool rescan(int ms = 20000) {
        int64_t before = rig->scanner->progress().passes_finished;
        if (!wait_until([&] { return rig->scanner->request_scan(); }, 5000)) return false;
        return wait_until([&] { return rig->idle() && rig->scanner->progress().passes_finished > before; }, ms);
    }
};

// M1: a root swapped for a symlink after it was added is refused; the walk never indexes the target.
static void test_root_swap(const std::string& tmp) {
    Svc s(tmp + "/s7");
    std::string lib = s.nas + "/v/Lib", away = s.nas + "/v/Lib.away", outside = s.root + "/outside";
    write_wav(lib + "/a.wav", 120);
    write_wav(lib + "/b.wav", 121);
    write_wav(outside + "/secret1.wav", 122);
    write_wav(outside + "/secret2.wav", 123);
    CHECK(s.svc->add(lib) == RootResult::Ok);
    CHECK(wait_until([&] { return s.rig->tracks_of(lib) == 2 && s.rig->idle(); }, 20000));
    std::string digest = tree_digest(outside);
    CHECK(::rename(lib.c_str(), away.c_str()) == 0);
    CHECK(::symlink(outside.c_str(), lib.c_str()) == 0);
    CHECK(s.rescan());
    CHECK(s.rig->tracks() == 2);                                   // nothing of the outside tree was indexed
    CHECK(s.rig->count("SELECT count(*) FROM tracks WHERE status='online'") == 0);
    CHECK(s.state_of(lib) == "offline");
    CHECK(tree_digest(outside) == digest);
    // put the folder back: the root recovers by itself
    CHECK(::unlink(lib.c_str()) == 0 && ::rename(away.c_str(), lib.c_str()) == 0);
    CHECK(s.rescan());
    CHECK(s.state_of(lib) == "online" && s.rig->tracks_of(lib) == 2 && s.rig->count("SELECT count(*) FROM tracks WHERE status='online'") == 2);
    // an env-style root (never pinned) records its real path at its first walk
    Svc e(tmp + "/s7b");
    write_wav(e.nas + "/m/a.wav", 124);
    write_wav(outside + "/x.wav", 125);
    CHECK(e.rig->scanner->add_root(e.nas + "/m"));
    CHECK(wait_until([&] { return e.rig->tracks() == 1 && e.rig->idle(); }, 20000));
    CHECK(::rename((e.nas + "/m").c_str(), (e.nas + "/m.away").c_str()) == 0 && ::symlink(outside.c_str(), (e.nas + "/m").c_str()) == 0);
    CHECK(e.rescan());
    CHECK(e.rig->tracks() == 1 && e.rig->count("SELECT count(*) FROM tracks WHERE status='online'") == 0);
    rm_rf(tmp + "/s7");
    rm_rf(tmp + "/s7b");
}

// M2: removing an idle root does not wait for the walk of another root.
static void test_remove_latency(const std::string& tmp) {
    Svc s(tmp + "/s8");
    std::string small = s.nas + "/v/Small", big = s.nas + "/v/Big";
    write_wav(small + "/a.wav", 130);
    for (int i = 0; i < 4000; ++i) write_wav(big + "/Album " + std::to_string(i % 20) + "/t" + std::to_string(i) + ".wav", 200 + (i % 97));
    CHECK(s.svc->add(small) == RootResult::Ok);
    CHECK(wait_until([&] { return s.rig->tracks_of(small) == 1 && s.rig->idle(); }, 20000));
    CHECK(s.svc->add(big) == RootResult::Ok);
    ScanProgress p;
    CHECK(wait_until([&] { p = s.rig->scanner->progress(); return p.scanning && p.root_id == s.rig->ids->root_id(big) && p.files_seen > 20; }, 15000));
    int64_t seen_before = s.rig->scanner->progress().files_seen;
    int64_t t0 = mono_ms(), removed = -1;
    CHECK(s.svc->remove(s.rig->ids->root_id(small), &removed) == RootResult::Ok);
    int64_t ms = mono_ms() - t0;
    bool still = s.rig->scanner->scanning();
    std::printf("remove of an idle root during another root's walk: %lld ms (walk still running: %d)\n", (long long)ms, int(still));
    CHECK(removed == 1 && s.rig->tracks_of(small) == 0);
    // Not timing-based: if remove had waited for the other root's walk, that walk would be over when it returns.
    if (seen_before < 2000) CHECK(still);
    CHECK(ms < 5000);
    CHECK(wait_until([&] { return s.rig->tracks_of(big) == 4000 && s.rig->idle(); }, 60000));   // the big walk was not disturbed
    rm_rf(tmp + "/s8");
}

// M3: album folders with names that look like system folders are indexed.
static void test_album_names(const std::string& tmp) {
    Svc s(tmp + "/s9");
    std::string lib = s.nas + "/v/Lib";
    int i = 0;
    for (const char* n : {"Recycled", "Recycler", "Temporary Items", "Network Trash Folder", "lost+found", "Backups.backupdb", "@Artist", "#1 Hits"})
        write_wav(lib + "/" + n + "/t.wav", 140 + i++);
    write_wav(lib + "/@eaDir/th.wav", 160);
    write_wav(lib + "/#recycle/old.wav", 161);
    write_wav(lib + "/$RECYCLE.BIN/old.wav", 162);
    write_wav(lib + "/.snapshot/old.wav", 163);
    CHECK(s.svc->add(lib) == RootResult::Ok);
    CHECK(wait_until([&] { return s.rig->tracks_of(lib) == 8 && s.rig->idle(); }, 20000));
    CHECK(s.rig->tracks() == 8);
    rm_rf(tmp + "/s9");
}

// M4: only the contract states are ever reported; a root that cannot be read says so.
static void test_states(const std::string& tmp) {
    Svc s(tmp + "/s10");
    std::string lib = s.nas + "/v/Lib";
    write_wav(lib + "/a.wav", 170);
    CHECK(s.svc->add(lib) == RootResult::Ok);
    std::set<std::string> seen;
    wait_until([&] { seen.insert(s.state_of(lib)); return s.state_of(lib) == "online" && s.rig->idle(); }, 20000);
    for (auto& st : seen) CHECK(st == "online" || st == "offline" || st == "unreadable" || st == "scanning");
    CHECK(s.state_of(lib) == "online");
    if (::geteuid() == 0) { std::printf("SKIP unreadable-root state test (running as root)\n"); rm_rf(tmp + "/s10"); return; }
    ::chmod(lib.c_str(), 0000);
    CHECK(s.rescan());
    CHECK(s.state_of(lib) == "unreadable");
    CHECK(s.rig->tracks_of(lib) == 1 && s.rig->count("SELECT count(*) FROM tracks WHERE status='online'") == 0);   // rows kept, offline
    ::chmod(lib.c_str(), 0755);
    CHECK(s.rescan());
    CHECK(s.state_of(lib) == "online" && s.rig->count("SELECT count(*) FROM tracks WHERE status='online'") == 1);
    rm_rf(tmp + "/s10");
}

// L1: a pass blocked on a dead mount is abandoned once and nothing piles up behind it (hooks builds only).
static void test_hung_mount(const std::string& tmp) {
#ifdef FIDENNE_TEST_HOOKS
    std::string flag = tmp + "/discover.hang";
    touch(flag);
    ::setenv("FIDENNE_TEST_DISCOVER_HANG_FLAG", flag.c_str(), 1);
    std::string nas = tmp + "/h1/nas";
    write_wav(nas + "/v/music/a.wav", 180);
    DiscoverOptions o;
    o.bases = {nas};
    o.max_ms = 300;
    int th0 = thread_count();
    int64_t t0 = mono_ms();
    DiscoverResult r = discover_music_folders(o);
    CHECK(r.truncated && r.truncated_by == "time" && mono_ms() - t0 < 4000);
    CHECK(discover_abandoned_walkers() == 1);
    for (int i = 0; i < 5; ++i) {
        DiscoverResult again = discover_music_folders(o);   // no new thread, no new descriptor
        CHECK(again.truncated_by == "stuck" && again.candidates.empty());
    }
    CHECK(thread_count() <= th0 + 1);
    Svc s(tmp + "/h2");
    CHECK(!s.svc->start_detection());                          // refused while a walker is stuck
    ::unlink(flag.c_str());                                    // the mount "comes back"
    CHECK(wait_until([&] { return discover_abandoned_walkers() == 0; }, 5000));
    ::unsetenv("FIDENNE_TEST_DISCOVER_HANG_FLAG");
    DiscoverResult ok = discover_music_folders(o);
    CHECK(!ok.truncated && find_cand(ok, "music"));
    rm_rf(tmp + "/h1");
    rm_rf(tmp + "/h2");
#else
    (void)tmp;
    std::printf("SKIP hung-mount test (needs a FIDENNE_TEST_HOOKS build)\n");
#endif
}

// M1: ~/Music is both a locally added root and a desktop detection base. Neither
// may expose the home directory after a swap. The localized base must still work.
static void test_desktop_music_swap(const std::string& home, const RootsOptions& app) {
    const std::string music = home + "/Music";
    Config cfg = env_cfg();
    cfg.config_dir = home + "/config";
    mkd(cfg.config_dir);
    SettingsStore st(cfg.settings_json(), cfg);
    st.load();
    Rig rig(home + "/rig");
    RootsService svc(*rig.scanner, *rig.ids, st, app);
    CHECK(svc.add(music, false) == RootResult::Ok);
    CHECK(wait_until([&] { return rig.scanner->progress().passes_finished > 0 && rig.idle(); }, 20000));
    RootsAdapter adapter(svc, *rig.scanner, "app");
    AdminEnv e;
    e.folders = &adapter;
    e.config_dir = cfg.config_dir;
    e.host_type = "app";
    e.secret = Bytes(32, 5);
    AdminRpc rpc(e);
    Caller admin;
    admin.role = Role::Admin;
    auto top = [&] { return rpc.handle(admin, "admin.folders.browse", json::object()); };
    AdminReply before = top();
    CHECK(before.result == "ok" && before.data["dirs"].size() == 2 && before.data["dirs"][0]["label"] == "Music");
    CHECK(adapter.root_bases().empty());
    CHECK(::rename(music.c_str(), (music + ".real").c_str()) == 0 && ::symlink(home.c_str(), music.c_str()) == 0);
    AdminReply after = top();
    CHECK(after.result == "ok" && after.data["label"] == "음악" && after.data["parent_id"].is_null());
    CHECK(adapter.detection_bases() == std::vector<std::string>{home + "/음악"});
    CHECK(svc.add(home, true) == RootResult::OutsideBase);
    CHECK(::unlink(music.c_str()) == 0 && ::rename((music + ".real").c_str(), music.c_str()) == 0);
    CHECK(top().data["dirs"] == before.data["dirs"]);
}

// L2/L3/L6/L7 and the desktop host bases.
static void test_misc(const std::string& tmp) {
    {   // L2: the node bound
        std::string nas = tmp + "/m1/nas";
        for (int a = 0; a < 20; ++a)
            for (int b = 0; b < 60; ++b) mkd(nas + "/a" + std::to_string(a) + "/b" + std::to_string(b));
        write_wav(nas + "/a0/music/t.wav", 190);
        DiscoverOptions o;
        o.bases = {nas};
        o.max_nodes = 300;
        DiscoverResult r = discover_music_folders(o);
        CHECK(r.nodes <= 300 && r.truncated && r.truncated_by == "dirs");
        CHECK(find_cand(r, "music"));
    }
    if (::geteuid() != 0) {   // L3: ~/Music behind a home we may not enter is "not there"
        std::string h = tmp + "/m2/home/kim";
        write_wav(h + "/Music/a.wav", 191);
        ::chmod(h.c_str(), 0000);
        DiscoverOptions o;
        o.direct = {h + "/Music"};
        DiscoverResult r = discover_music_folders(o);
        ::chmod(h.c_str(), 0755);
        CHECK(r.candidates.empty() && r.unreadable.empty());
    }
    {   // L6: auto-add applies the same base check as a person's add
        std::string root = tmp + "/m3", nas = root + "/nas";
        write_wav(nas + "/v/music/a.wav", 192);
        Svc s(root, true);
        RootsOptions ro;
        ro.discover.bases = {nas};
        ro.allowed_bases = {root + "/elsewhere"};
        mkd(root + "/elsewhere");
        ro.auto_add = true;
        RootsService svc(*s.rig->scanner, *s.rig->ids, *s.settings, ro);
        svc.start_detection();
        CHECK(wait_until([&] { return svc.discovery().detected_ms > 0; }, 15000));
        CHECK(svc.discovery().auto_added.empty() && svc.list().empty() && !s.settings->load_roots().configured);
        CHECK(svc.allowed_bases().size() == 1);
    }
    {   // L7: stop() while another thread keeps asking for detection: no race (TSan), no pass left running
        std::string root = tmp + "/m4", nas = root + "/nas";
        write_wav(nas + "/v/music/a.wav", 193);
        Svc s(root, false);
        std::atomic<bool> go{true};
        std::thread t([&] { while (go) { s.svc->start_detection(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); } });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        s.svc->stop();
        go = false;
        t.join();
        CHECK(!s.svc->start_detection());
    }
    {   // desktop host: the user's own music folders, the localized XDG one included; nothing auto-added
        std::string home = tmp + "/m5/home";
        mkd(home + "/.config");
        mkd(home + "/Music");
        write_wav(home + "/음악/a.wav", 194);
        touch(home + "/.config/user-dirs.dirs", "# comment\nXDG_DESKTOP_DIR=\"$HOME/Desktop\"\nXDG_MUSIC_DIR=\"$HOME/음악\"\n");
        const char* old_home = std::getenv("HOME");
        std::string saved = old_home ? old_home : "";
        const char* old_xdg = std::getenv("XDG_CONFIG_HOME");
        std::string saved_xdg = old_xdg ? old_xdg : "";
        ::setenv("HOME", home.c_str(), 1);
        ::unsetenv("XDG_CONFIG_HOME");
        DiscoverOptions d = desktop_discover_options();
        RootsOptions app = RootsOptions::for_host("app");
        ::setenv("HOME", saved.c_str(), 1);
        if (old_xdg) ::setenv("XDG_CONFIG_HOME", saved_xdg.c_str(), 1);
        CHECK(d.direct.size() == 2 && d.direct[0] == home + "/Music" && d.direct[1] == home + "/음악");
        CHECK(!app.auto_add && !app.allowed_bases.empty());   // confined on every host, nothing added by itself
        DiscoverResult r = discover_music_folders(d);
        CHECK(r.candidates.size() == 2 && find_cand(r, "음악") && find_cand(r, "음악")->audio_sampled == 1);
        // Keep the browse test inside this fixture even on hosts that also detect /Volumes.
        auto& bases = app.allowed_bases;
        bases.erase(std::remove(bases.begin(), bases.end(), "/Volumes"), bases.end());
        test_desktop_music_swap(home, app);
    }
    rm_rf(tmp + "/m1"); rm_rf(tmp + "/m2"); rm_rf(tmp + "/m3"); rm_rf(tmp + "/m4"); rm_rf(tmp + "/m5");
}

// N1: a root refused as moved is probed on its own; it does not start a pass over every root at each probe interval.
static void test_moved_root_no_loop(const std::string& tmp) {
    Svc s(tmp + "/s11", false, 1);   // probe interval 1 s
    std::string music = s.nas + "/v/music", other = s.nas + "/v/other", away = s.nas + "/v/music.real", outside = s.root + "/outside";
    write_wav(music + "/a.wav", 180);
    for (int i = 0; i < 30; ++i) write_wav(other + "/al/t" + std::to_string(i) + ".wav", 181 + i);
    write_wav(outside + "/x.wav", 230);
    CHECK(s.svc->add(music) == RootResult::Ok);
    CHECK(s.svc->add(other) == RootResult::Ok);
    CHECK(wait_until([&] { return s.rig->tracks_of(music) == 1 && s.rig->tracks_of(other) == 30 && s.rig->idle(); }, 30000));
    CHECK(::rename(music.c_str(), away.c_str()) == 0 && ::symlink(outside.c_str(), music.c_str()) == 0);
    CHECK(s.rescan());
    CHECK(s.state_of(music) == "offline");
    int64_t p0 = s.rig->scanner->progress().passes_finished;
    std::this_thread::sleep_for(std::chrono::seconds(6));   // six probe intervals
    int64_t passes = s.rig->scanner->progress().passes_finished - p0;
    std::printf("passes over 6 s with a moved root (probe interval 1 s): %lld\n", (long long)passes);
    CHECK(passes <= 1);
    CHECK(s.state_of(music) == "offline" && s.state_of(other) == "online");
    CHECK(s.rig->tracks_of(music) == 1 && s.rig->count("SELECT count(*) FROM tracks WHERE root_id=?1 AND status='online'", s.rig->ids->root_id(music)) == 0);
    CHECK(s.rig->tracks() == 31);                                   // nothing of the outside tree
    // put the folder back: the probe notices on its own and the root comes back
    CHECK(::unlink(music.c_str()) == 0 && ::rename(away.c_str(), music.c_str()) == 0);
    CHECK(wait_until([&] { return s.state_of(music) == "online" && s.rig->tracks_of(music) == 1 && s.rig->idle(); }, 15000));
    CHECK(s.rig->count("SELECT count(*) FROM tracks WHERE root_id=?1 AND status='online'", s.rig->ids->root_id(music)) == 1);
    rm_rf(tmp + "/s11");
}

// N2: a persisted root written with a trailing slash or "//" / "/./" is still indexed; a symlinked spelling (H1) is kept
// as written and refused as moved, never followed to its target nor rewritten to it in settings.json.
static void test_noncanonical_roots(const std::string& tmp) {
    std::string root = tmp + "/s12", nas = root + "/nas", music = nas + "/v/music", other = nas + "/v/other", cfgdir = root + "/config";
    write_wav(music + "/a.wav", 240);
    write_wav(music + "/b.wav", 241);
    write_wav(other + "/c.wav", 242);
    mkd(cfgdir);
    CHECK(::symlink(other.c_str(), (nas + "/v/other-link").c_str()) == 0);
    Config cfg = env_cfg();
    cfg.config_dir = cfgdir;
    std::string gone = nas + "/v/not-mounted-yet";
    {
        std::ofstream f(cfg.settings_json());
        f << "{\"music_roots\":[{\"path\":\"" << music << "/\",\"origin\":\"auto\"},"
          << "{\"path\":\"" << nas << "//v/./music\",\"origin\":\"user\"},"   // the same folder again
          << "{\"path\":\"" << nas << "/v/other-link\",\"origin\":\"user\"},"
          << "{\"path\":\"" << gone << "/\",\"origin\":\"user\"}]}\n";
    }
    SettingsStore st(cfg.settings_json(), cfg);
    st.load();
    std::vector<std::string> init = RootsService::initial_roots(st);
    std::string other_link = nas + "/v/other-link";
    CHECK(init.size() == 3);
    CHECK(init.size() == 3 && init[0] == music && init[1] == other_link && init[2] == gone);
    {
        Rig rig(root + "/rig", init, 1, false);
        RootsOptions ro;
        ro.discover.bases = {nas};
        ro.allowed_bases = {nas};
        ro.auto_add = false;
        RootsService svc(*rig.scanner, *rig.ids, st, ro);
        rig.start();
        CHECK(wait_until([&] { return rig.tracks_of(music) == 2 && rig.idle() && rig.scanner->progress().passes_finished >= 1; }, 20000));
        CHECK(rig.count("SELECT count(*) FROM tracks WHERE status='online'") == 2);   // nothing through the link
        CHECK(rig.tracks_of(other_link) == 0 && rig.tracks_of(other) == 0);
        std::map<std::string, RootInfo> by;
        for (auto& r : svc.list()) by[r.path] = r;
        CHECK(by.size() == 3 && by[music].state == "online" && by[music].origin == "auto" && by[other_link].state == "offline");
        CHECK(by.count(other) == 0);   // the target never becomes a root
        CHECK(by[gone].state == "offline" || by[gone].state == "scanning");   // not mounted: offline, not an error
        int64_t p0 = rig.scanner->progress().passes_finished;
        std::this_thread::sleep_for(std::chrono::seconds(4));
        CHECK(rig.scanner->progress().passes_finished - p0 <= 1);   // and no pass loop behind it
        // the list the service holds matches the scanner's: removing by id works and is saved
        int64_t removed = -1;
        CHECK(svc.remove(rig.ids->root_id(music), &removed) == RootResult::Ok && removed == 2);
        RootsState after = st.load_roots();
        bool still = false, link_kept = false, target_written = false;
        for (auto& r : after.roots) {
            still = still || r.path == music || r.path == music + "/";
            link_kept = link_kept || r.path == other_link;
            target_written = target_written || r.path == other;
        }
        CHECK(!still);
        CHECK(link_kept && !target_written);   // the save keeps the spelling, never the resolved target
        svc.stop();
    }
    rm_rf(root);
}

// H1: a persisted root swapped for a symlink to a folder outside the allowed base while the Core is down is refused
// at the next start (offline, moved): nothing of the target is indexed and its path is never listed or saved.
static void test_restart_swap(const std::string& tmp) {
    std::string root = tmp + "/s14", nas = root + "/nas", music = nas + "/v/music", outside = root + "/outside";
    std::string away = nas + "/v/music.real", extra = nas + "/v/extra";
    write_wav(music + "/a.wav", 250);
    write_wav(outside + "/secret1.wav", 251);
    write_wav(outside + "/secret2.wav", 252);
    {
        Svc s(root);
        CHECK(s.svc->add(music) == RootResult::Ok);
        CHECK(wait_until([&] { return s.rig->tracks_of(music) == 1 && s.rig->idle(); }, 20000));
        s.svc->stop();
    }
    CHECK(::rename(music.c_str(), away.c_str()) == 0 && ::symlink(outside.c_str(), music.c_str()) == 0);   // while down
    write_wav(extra + "/e.wav", 253);
    Config cfg = env_cfg();
    cfg.config_dir = root + "/config";
    SettingsStore st(cfg.settings_json(), cfg);
    st.load();
    std::vector<std::string> init = RootsService::initial_roots(st);
    CHECK(init.size() == 1 && init[0] == music);   // the spelling, not the target
    {
        Rig rig(root + "/rig2", init, 1, false);   // a new library (the first run's ids do not carry over)
        RootsOptions ro;
        ro.discover.bases = {nas};
        ro.allowed_bases = {nas};
        ro.auto_add = false;
        RootsService svc(*rig.scanner, *rig.ids, st, ro);
        rig.start();
        CHECK(wait_until([&] { return rig.idle() && rig.scanner->progress().passes_finished >= 1; }, 20000));
        int64_t p0 = rig.scanner->progress().passes_finished;
        std::this_thread::sleep_for(std::chrono::seconds(3));   // three probe intervals
        CHECK(rig.scanner->progress().passes_finished - p0 <= 1);   // refused quietly, no pass loop
        int64_t secret = rig.count("SELECT count(*) FROM tracks WHERE CAST(rel_path AS TEXT) LIKE 'secret%'");
        std::printf("restart swap: %lld rows from the outside tree\n", (long long)secret);
        CHECK(secret == 0);
        CHECK(rig.count("SELECT count(*) FROM tracks WHERE status='online'") == 0);
        auto l = svc.list();
        CHECK(l.size() == 1 && l[0].path == music && l[0].state == "offline");
        // a later save (another folder added) writes the spelling back as it was, never the target
        CHECK(svc.add(extra) == RootResult::Ok);
        CHECK(wait_until([&] { return rig.tracks_of(extra) == 1 && rig.idle(); }, 20000));
        RootsState after = st.load_roots();
        bool kept = false, target = false;
        for (auto& r : after.roots) { kept = kept || r.path == music; target = target || r.path.compare(0, outside.size(), outside) == 0; }
        CHECK(after.roots.size() == 2 && kept && !target);
        CHECK(rig.count("SELECT count(*) FROM tracks WHERE CAST(rel_path AS TEXT) LIKE 'secret%'") == 0);
        svc.stop();
    }
    rm_rf(root);
}

// ---------------------------------------------------------------- core-wire
// The admin RPC with the real adapter over RootsService: browse / add / list / remove / rescan / health,
// the refusals a network caller gets, and the local socket's unconfined add.
static void test_adapter(const std::string& tmp) {
    Svc s(tmp + "/w1");
    const std::string nas = s.nas, outside = s.root + "/outside";
    write_wav(nas + "/vol/music/a.wav", 301);
    write_wav(nas + "/vol/music/b.wav", 302);
    write_wav(nas + "/vol/My Music/c.wav", 303);
    write_wav(outside + "/x.wav", 304);
    // Digests of the music folders themselves (the test adds and removes a link next to them, in vol/).
    std::string digest0 = tree_digest(nas + "/vol/music") + tree_digest(nas + "/vol/My Music"), digest_out0 = tree_digest(outside);
    RootsAdapter ad(*s.svc, *s.rig->scanner, "headless");
    AdminEnv e;
    e.settings = s.settings.get();
    e.folders = &ad;
    e.secret = Bytes(32, 5);
    e.host_type = "headless";
    e.config_dir = s.cfg.config_dir;
    e.backup_dir = s.cfg.config_dir + "/backups";
    e.started_ms = now_unix_ms();
    AdminRpc rpc(e);
    Caller admin;
    admin.device_id = "7q7q7q7q7q7q7q7q7q7q7q7q7q";
    admin.role = Role::Admin;
    auto call = [&](const std::string& cmd, const json& args) { return rpc.handle(admin, cmd, args); };
    auto child = [](const AdminReply& r, const std::string& label) {
        if (r.result == "ok") for (auto& d : r.data["dirs"]) if (d.value("label", "") == label) return d.value("dir_id", "");
        return std::string();
    };

    CHECK(!ad.roots_locked() && ad.list().empty() && ad.walked_bases() == std::vector<std::string>{nas});
    AdminReply top = call("admin.folders.browse", json::object());
    CHECK(top.result == "ok" && top.data["label"] == "nas" && top.data["parent_id"].is_null() && top.data["addable"] == false);
    // The walked base itself: refused over the network and by the service; the shell may.
    AdminReply base_add = call("admin.folders.add", {{"dir_id", top.data["dir_id"]}});
    CHECK(base_add.result == "refused" && base_add.code == "outside_base");
    CHECK(s.svc->add(nas) == RootResult::OutsideBase && ad.list().empty());
    std::string vol = child(top, "vol");
    AdminReply v = call("admin.folders.browse", {{"dir_id", vol}});
    std::string music = child(v, "music"), jazz = child(v, "My Music");
    CHECK(v.result == "ok" && !music.empty() && !jazz.empty() && v.data["addable"] == true);

    AdminReply add = call("admin.folders.add", {{"dir_id", music}});
    CHECK(add.result == "ok" && add.data["scan_started"] == true && add.data["root_id"] == s.rig->ids->root_id(nas + "/vol/music"));
    std::string rid = add.data.value("root_id", "");
    CHECK(wait_until([&] { return s.rig->tracks_of(nas + "/vol/music") == 2 && s.rig->idle(); }, 20000));
    AdminReply l = call("admin.folders.list", json::object());
    CHECK(l.result == "ok" && l.data["folders"].size() == 1 && l.data["max_folders"] == 32);
    if (l.data["folders"].size() == 1) {
        const json& f = l.data["folders"][0];
        CHECK(f["root_id"] == rid && f["label"] == "music" && f["state"] == "online" && f["tracks"] == 2);
        CHECK(f["auto_added"] == false && f["locked"] == false && f["last_scan_ms"].is_number_integer() && f["last_scan_ms"].get<int64_t>() > 0);
        CHECK(!f.contains("path"));   // never a path over the network
    }
    CHECK(call("admin.folders.add", {{"dir_id", music}}).code == "exists");
    CHECK(call("admin.folders.add", {{"dir_id", vol}}).code == "overlaps");
    AdminReply v2 = call("admin.folders.browse", {{"dir_id", vol}});
    for (auto& d : v2.data["dirs"]) if (d["label"] == "music") CHECK(d["root_id"] == rid && d["addable"] == false);
    CHECK(v2.data["addable"] == false);
    // A link that is retargeted out of the base after it was listed: outside_base, nothing added.
    CHECK(::symlink((nas + "/vol/My Music").c_str(), (nas + "/vol/link").c_str()) == 0);
    std::string link = child(call("admin.folders.browse", {{"dir_id", vol}}), "link");
    CHECK(!link.empty());
    ::unlink((nas + "/vol/link").c_str());
    CHECK(::symlink(outside.c_str(), (nas + "/vol/link").c_str()) == 0);
    AdminReply esc = call("admin.folders.add", {{"dir_id", link}});
    CHECK(esc.result == "refused" && esc.code == "outside_base" && ad.list().size() == 1);
    CHECK(s.svc->add(nas + "/vol/link") == RootResult::OutsideBase);
    // health: counted from the adapter's states; rescan answers
    AdminReply h = call("admin.health", json::object());
    CHECK(h.result == "ok" && h.data["roots_online"] == 1 && h.data["roots_offline"] == 0 && h.data["roots_unreadable"] == 0 && h.data["tracks"] == 2);
    AdminReply rs = call("admin.rescan", json::object());
    CHECK(rs.result == "ok" && rs.data["started"].is_boolean());
    CHECK(wait_until([&] { return s.rig->idle(); }, 20000));
    CHECK(call("admin.rescan", {{"root_id", "0000000000000000000000000a"}}).code == "not_found");
    // candidates: refresh starts a pass; the added folder is not offered again; a second refresh is rate limited
    AdminReply c1 = call("admin.folders.candidates", {{"refresh", true}});
    CHECK(c1.result == "ok" && c1.data["candidates"].is_array());
    CHECK(wait_until([&] { return !s.svc->discovery().detecting; }, 15000));
    AdminReply c2 = call("admin.folders.candidates", json::object());
    CHECK(c2.result == "ok" && c2.data["detecting"] == false && c2.data["detected_ms"].is_number_integer());
    bool music_offered = false, jazz_offered = false;
    for (auto& c : c2.data["candidates"]) { music_offered |= c["label"] == "music"; jazz_offered |= c["label"] == "My Music"; }
    CHECK(!music_offered && jazz_offered);
    if (music_offered || !jazz_offered) {
        std::printf("candidates: %s\n", c2.data.dump().c_str());
        for (auto& c : s.svc->discovery().candidates) std::printf("  %s %s strong=%d\n", c.label.c_str(), c.state.c_str(), int(c.strong));
    }
    CHECK(call("admin.folders.candidates", {{"refresh", true}}).code == "rate_limited");
    std::string jazz_cand;
    for (auto& c : c2.data["candidates"]) if (c["label"] == "My Music") jazz_cand = c.value("cand_id", "");
    // settings.json cannot be written: busy, nothing changes (contract ask 2)
    std::string sj = s.cfg.settings_json();
    std::string kept = sj + ".kept";
    CHECK(::rename(sj.c_str(), kept.c_str()) == 0 && ::mkdir(sj.c_str(), 0700) == 0);
    AdminReply busy = call("admin.folders.add", {{"cand_id", jazz_cand}});
    CHECK(busy.result == "refused" && busy.code == "busy" && ad.list().size() == 1);
    CHECK(call("admin.folders.remove", {{"root_id", rid}}).code == "busy" && ad.list().size() == 1);
    CHECK(::rmdir(sj.c_str()) == 0 && ::rename(kept.c_str(), sj.c_str()) == 0);
    AdminReply cj = call("admin.folders.add", {{"cand_id", jazz_cand}});
    CHECK(cj.result == "ok" && ad.list().size() == 2);
    CHECK(wait_until([&] { return s.rig->tracks_of(nas + "/vol/My Music") == 1 && s.rig->idle(); }, 20000));
    // remove: the index rows go, the files stay
    AdminReply rm = call("admin.folders.remove", {{"root_id", rid}});
    CHECK(rm.result == "ok" && rm.data["removed_tracks"] == 2 && ad.list().size() == 1 && s.rig->tracks_of(nas + "/vol/music") == 0);
    CHECK(call("admin.folders.remove", {{"root_id", rid}}).code == "not_found");
    CHECK(call("admin.folders.remove", {{"root_id", cj.data.value("root_id", "")}}).result == "ok" && ad.list().empty());
    // The local socket (shell = admin) adds outside the bases; the network still cannot reach there.
    json sa = *rpc.socket_command({{"cmd", "folders.add"}, {"path", outside}});
    CHECK(sa["ok"] == true && sa["path"] == outside && ad.list().size() == 1);
    CHECK(ad.detection_bases() == std::vector<std::string>{nas} && ad.root_bases().empty());   // headless: the bases only
    CHECK(wait_until([&] { return s.rig->tracks_of(outside) == 1 && s.rig->idle(); }, 20000));
    // Desktop-app host: a folder the user added locally becomes a base (coordinator decision).
    RootsAdapter app(*s.svc, *s.rig->scanner, "app");
    CHECK(app.detection_bases() == std::vector<std::string>{nas} && app.root_bases() == std::vector<std::string>{outside});
    AdminEnv e2 = e;
    e2.folders = &app;
    e2.host_type = "app";
    AdminRpc rpc2(e2);
    AdminReply t2 = rpc2.handle(admin, "admin.folders.browse", json::object());
    CHECK(t2.result == "ok" && t2.data["label"] == "" && t2.data["dirs"].size() == 2 && t2.data["crumbs"].size() == 1);
    std::string out_id = child(t2, "outside");
    for (auto& d : t2.data["dirs"]) if (d["label"] == "outside") CHECK(d["root_id"] == sa["root_id"] && d["addable"] == false);
    AdminReply ob = rpc2.handle(admin, "admin.folders.browse", {{"dir_id", out_id}});
    CHECK(ob.result == "ok" && ob.data["parent_id"] == t2.data["dir_id"]);
    CHECK(rpc2.handle(admin, "admin.folders.add", {{"dir_id", out_id}}).code == "exists");
    // A root inside a music folder is not listed as a base twice.
    std::string vj = nas + "/vol/My Music";
    json sj2 = *rpc.socket_command({{"cmd", "folders.add"}, {"path", vj}});
    CHECK(sj2["ok"] == true && app.root_bases().size() == 1);
    CHECK(rpc.socket_command({{"cmd", "folders.remove"}, {"root_id", sj2.value("root_id", "")}})->value("ok", false));
    CHECK(rpc.socket_command({{"cmd", "folders.remove"}, {"root_id", sa.value("root_id", "")}})->value("ok", false));
    CHECK(app.detection_bases() == std::vector<std::string>{nas} && app.root_bases().empty());
    // State words: C-02's are the contract's; anything else reads as offline.
    CHECK(RootsAdapter::contract_state("online") == "online" && RootsAdapter::contract_state("unreadable") == "unreadable");
    CHECK(RootsAdapter::contract_state("scanning") == "scanning" && RootsAdapter::contract_state("pending") == "scanning");
    CHECK(RootsAdapter::contract_state("weird") == "offline" && RootsAdapter::contract_state("offline") == "offline");
    CHECK(::unlink((nas + "/vol/link").c_str()) == 0);
    CHECK(tree_digest(nas + "/vol/music") + tree_digest(nas + "/vol/My Music") == digest0 && tree_digest(outside) == digest_out0);   // read-only
    rm_rf(s.root);
}

// Offline reasons follow the root state through both RPC surfaces; only fixed words leave the scanner.
static void test_folder_reasons(const std::string& tmp) {
    Svc s(tmp + "/reasons");
    std::string lib = s.nas + "/Music", away = s.nas + "/away", other = s.nas + "/other";
    write_wav(lib + "/a.wav", 311);
    mkd(other);
    CHECK(s.svc->add(lib) == RootResult::Ok);
    CHECK(wait_until([&] { return s.rig->tracks_of(lib) == 1 && s.rig->idle(); }, 20000));
    struct Adapter : RootsAdapter {
        using RootsAdapter::RootsAdapter;
        std::string injected;
        std::vector<FolderRoot> list() override {
            auto rows = RootsAdapter::list();
            if (!injected.empty()) for (auto& r : rows) r.reason = injected;
            return rows;
        }
    } ad(*s.svc, *s.rig->scanner, "headless");
    AdminEnv env;
    env.settings = s.settings.get();
    env.folders = &ad;
    env.secret = Bytes(32, 6);
    env.config_dir = s.cfg.config_dir;
    AdminRpc rpc(env);
    Caller admin;
    admin.role = Role::Admin;
    auto verify = [&](const std::string& state, const std::string& why) {
        auto reply = rpc.handle(admin, "admin.folders.list", json::object());
        auto local = rpc.socket_command({{"cmd", "folders.list"}});
        CHECK(reply.result == "ok" && reply.data.dump().find(s.nas) == std::string::npos);
        auto matches = [&](const json& data) {
            if (!data.contains("folders") || data["folders"].size() != 1) return false;
            const auto& r = data["folders"][0];
            return r.contains("state") && r["state"] == state &&
                   (why.empty() ? !r.contains("reason") : r.contains("reason") && r["reason"] == why);
        };
        CHECK(matches(reply.data));
        CHECK(local && matches(*local));
    };
    CHECK(::rename(lib.c_str(), away.c_str()) == 0 && s.rescan());
    verify("offline", "unreachable");           // reason_unplugged
    ad.injected = "/unknown/private";
    verify("offline", "");                      // reason_unknown_word_not_sent
    ad.injected = "lost_during_scan"; verify("offline", "unreachable");
    ad.injected = "empty_mount"; verify("offline", "empty");
    ad.injected = "io_error"; verify("offline", "io_error");
    ad.injected.clear();
    mkd(lib);
    CHECK(s.rescan());
    verify("offline", "empty");                 // reason_empty
    CHECK(::rmdir(lib.c_str()) == 0 && ::symlink(other.c_str(), lib.c_str()) == 0 && s.rescan());
    verify("offline", "moved");                 // reason_moved
    CHECK(::unlink(lib.c_str()) == 0 && ::rename(away.c_str(), lib.c_str()) == 0 && s.rescan());
    verify("online", "");                       // reason_cleared
    ad.injected = "moved"; verify("online", "");
    ad.injected.clear();
    if (::geteuid() != 0) {
        CHECK(::chmod(lib.c_str(), 0000) == 0 && s.rescan());
        verify("unreadable", "unreadable");     // reason_unreadable
        CHECK(::chmod(lib.c_str(), 0755) == 0 && s.rescan());
        verify("online", "");
    } else std::printf("SKIP reason_unreadable (running as root)\n");
}

// N5: an unreadable root is "unreadable" in admin.health and in the library summary, not "offline".
static void test_unreadable_counts(const std::string& tmp) {
    if (::geteuid() == 0) { std::printf("SKIP unreadable-root count test (running as root)\n"); return; }
    Svc s(tmp + "/w2");
    std::string lib = s.nas + "/v/Lib";
    write_wav(lib + "/a.wav", 310);
    CHECK(s.svc->add(lib) == RootResult::Ok);
    CHECK(wait_until([&] { return s.state_of(lib) == "online" && s.rig->idle(); }, 20000));
    RootsAdapter ad(*s.svc, *s.rig->scanner, "headless");
    AdminEnv e;
    e.settings = s.settings.get();
    e.folders = &ad;
    e.secret = Bytes(32, 6);
    e.config_dir = s.cfg.config_dir;
    e.backup_dir = s.cfg.config_dir + "/backups";
    e.started_ms = now_unix_ms();
    AdminRpc rpc(e);
    Caller admin;
    admin.role = Role::Admin;
    Library library(s.rig->db, s.rig->mu);
    ::chmod(lib.c_str(), 0000);
    CHECK(s.rescan());
    AdminReply h = rpc.handle(admin, "admin.health", json::object());
    CHECK(h.data["roots_unreadable"] == 1 && h.data["roots_offline"] == 0 && h.data["roots_online"] == 0);
    bool warn = false;
    for (auto& w : h.data["warnings"]) warn |= w == "root_unreadable";
    CHECK(warn);
    AdminReply l = rpc.handle(admin, "admin.folders.list", json::object());
    CHECK(l.data["folders"].size() == 1 && l.data["folders"][0]["state"] == "unreadable");
    // The library summary (v1 core.health) keeps the v1 meaning: roots_offline counts every root that is not
    // online, unreadable ones included; roots_unreadable (v1.1) says how many of them are unreadable (review L1).
    json sum = library.health_summary();
    CHECK(sum["roots_unreadable"] == 1 && sum["roots_offline"] == 1 && sum["roots_online"] == 0);
    ::chmod(lib.c_str(), 0755);
    CHECK(s.rescan());
    sum = library.health_summary();
    CHECK(sum["roots_unreadable"] == 0 && sum["roots_online"] == 1);
    rm_rf(s.root);
}

// rescan_interval_min 0 is "off" (it used to start a pass every second) and a new interval applies live.
static void test_rescan_interval(const std::string& tmp) {
    std::string root = tmp + "/w3", lib = root + "/lib";
    write_wav(lib + "/a.wav", 320);
    // Start immediately as before. Argument 3 is now probe seconds (well beyond this test).
    Rig rig(root + "/rig", {lib}, 3600, true);
    rig.scanner->set_rescan_interval_min(0);   // Restore the old third argument: periodic rescans off.
    CHECK(wait_until([&] { return rig.idle() && rig.scanner->progress().passes_finished >= 1; }, 20000));
    CHECK(rig.scanner->rescan_interval_min() == 0);
    int64_t n = rig.scanner->progress().passes_finished;
    std::this_thread::sleep_for(std::chrono::milliseconds(3500));
    CHECK(rig.scanner->progress().passes_finished == n);   // no periodic pass while off
    rig.scanner->set_rescan_interval_min(360);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK(rig.scanner->rescan_interval_min() == 360 && rig.scanner->progress().passes_finished == n);   // retimed, not run now
    rig.scanner->set_rescan_interval_min(0);
    CHECK(rig.scanner->request_scan());   // a requested pass still runs while periodic passes are off
    CHECK(wait_until([&] { return rig.idle() && rig.scanner->progress().passes_finished == n + 1; }, 20000));
    rm_rf(root);
}

// C-12: the scanner sleeps until the next probe/rescan (both long here) and every control word wakes it at once.
static void test_scanner_wakes(const std::string& tmp) {
    const std::string root = tmp + "/wakes", music = root + "/music";
    write_wav(music + "/a.wav", 500);
    Rig rig(root + "/rig", {music}, 60, false);
    rig.scanner->start(false, 60, 60);
    CHECK(wait_until([&] { return rig.tracks_of(music) == 1 && rig.idle() && rig.scanner->progress().passes_finished >= 1; }, 20000));

    // wakes_for_request: request_scan() wakes the waiting loop and the pass starts at once.
    {
        int64_t before = rig.scanner->progress().passes_finished;
        CHECK(rig.scanner->request_scan());
        int64_t elapsed = time_until([&] { return rig.scanner->scanning() || rig.scanner->progress().passes_finished > before; }, 2000);
        if (elapsed < 0 || elapsed >= 200) std::printf("request wake: %lld ms\n", (long long)elapsed);
        CHECK(elapsed >= 0 && elapsed < 200);
        CHECK(wait_until([&] { return rig.idle() && rig.scanner->progress().passes_finished == before + 1; }, 20000));
    }

    // wakes_for_retime: changing the rescan interval wakes the loop and recomputes its deadline at once.
    {
        int64_t before = rig.scanner->next_rescan_ms();
        rig.scanner->set_rescan_interval_min(1);
        int64_t elapsed = time_until([&] {
            int64_t next = rig.scanner->next_rescan_ms();
            return next != before && next < before;
        }, 2000);
        if (elapsed < 0 || elapsed >= 200) std::printf("retime wake: %lld ms\n", (long long)elapsed);
        CHECK(elapsed >= 0 && elapsed < 200);
        CHECK(rig.scanner->rescan_interval_min() == 1);
        int64_t prev = rig.scanner->next_rescan_ms();
        rig.scanner->set_rescan_interval_min(60);
        CHECK(wait_until([&] { return rig.scanner->next_rescan_ms() != prev; }, 2000));
        CHECK(rig.scanner->rescan_interval_min() == 60);
    }

    // wakes_for_stop: stopping from the long wait returns at once.
    {
        int64_t t0 = mono_ms();
        rig.scanner->stop();
        int64_t elapsed = mono_ms() - t0;
        if (elapsed >= 200) std::printf("stop wake: %lld ms\n", (long long)elapsed);
        CHECK(elapsed < 200);
    }
    rm_rf(root);
}

// core-wire review M1: on the desktop-app host a folder the user added locally is a browse base only while its
// path is a plain folder. Replaced by a link (to a folder above it, or to "/"), live or while the Core was down,
// it is no base any more and a network browse reaches nothing outside the bases.
static void test_app_swap(const std::string& tmp) {
    const std::string root = tmp + "/w4";
    const std::string music = root + "/data/music", away = music + ".real", inner = root + "/nas/v/jazz";
    write_wav(music + "/a.wav", 401);
    write_wav(root + "/secret/s.wav", 402);
    write_wav(inner + "/j.wav", 403);
    Caller admin;
    admin.device_id = "7q7q7q7q7q7q7q7q7q7q7q7q7q";
    admin.role = Role::Admin;
    auto labels = [](const AdminReply& r) {
        std::set<std::string> out;
        if (r.result == "ok") for (auto& d : r.data["dirs"]) out.insert(d.value("label", ""));
        return out;
    };
    auto child = [](const AdminReply& r, const std::string& label) {
        if (r.result == "ok") for (auto& d : r.data["dirs"]) if (d.value("label", "") == label) return d.value("dir_id", "");
        return std::string();
    };
    // Names that only exist outside every base (the Core's config folder among them).
    auto leaks = [&](const AdminReply& r) {
        for (auto& l : labels(r)) if (l == "secret" || l == "config" || l == "data" || l == "rig" || l == "etc" || l == "usr") return true;
        return false;
    };
    auto has = [](const std::vector<std::string>& v, const std::string& x) { return std::find(v.begin(), v.end(), x) != v.end(); };
    auto all_bases = [](RootsAdapter& a) {
        std::vector<std::string> v = a.detection_bases(), r = a.root_bases();
        v.insert(v.end(), r.begin(), r.end());
        return v;
    };
    auto env_for = [&](Svc& s, FolderRoots& f, const std::string& host) {
        AdminEnv e;
        e.settings = s.settings.get();
        e.folders = &f;
        e.secret = Bytes(32, 5);
        e.host_type = host;
        e.config_dir = s.cfg.config_dir;
        e.backup_dir = s.cfg.config_dir + "/backups";
        e.started_ms = now_unix_ms();
        return e;
    };
    {
        Svc s(root);
        RootsAdapter ad(*s.svc, *s.rig->scanner, "headless");
        AdminRpc rpc(env_for(s, ad, "headless"));
        json sa = *rpc.socket_command({{"cmd", "folders.add"}, {"path", music}});   // shell = admin: outside the bases
        json sj = *rpc.socket_command({{"cmd", "folders.add"}, {"path", inner}});   // inside a base
        CHECK(sa["ok"] == true && sj["ok"] == true);
        CHECK(wait_until([&] { return s.rig->tracks_of(music) == 1 && s.rig->tracks_of(inner) == 1 && s.rig->idle(); }, 20000));
        RootsAdapter app(*s.svc, *s.rig->scanner, "app");
        AdminRpc rpc2(env_for(s, app, "app"));
        auto browse = [&](const json& a) { return rpc2.handle(admin, "admin.folders.browse", a); };
        AdminReply top = browse(json::object());
        CHECK(top.result == "ok" && labels(top) == (std::set<std::string>{"nas", "music"}));
        std::string mid = child(top, "music");
        CHECK(!mid.empty() && has(all_bases(app), music));

        // Live swap: the folder is moved away and a link to the folder two levels up takes its place.
        CHECK(::rename(music.c_str(), away.c_str()) == 0 && ::symlink(root.c_str(), music.c_str()) == 0);
        CHECK(!has(all_bases(app), music) && !has(all_bases(app), root));
        AdminReply t2 = browse(json::object());
        CHECK(t2.result == "ok" && t2.data["label"] == "nas" && !leaks(t2));   // one base left: nas itself
        AdminReply sw = browse({{"dir_id", mid}});
        CHECK(sw.result == "refused" && (sw.code == "outside_base" || sw.code == "not_found") && !leaks(sw));
        if (sw.result == "ok") std::printf("M1 swapped-root browse lists: %s\n", sw.data["dirs"].dump().c_str());
        CHECK(rpc2.handle(admin, "admin.folders.add", {{"dir_id", mid}}).result == "refused");

        // The same with a link to "/".
        CHECK(::unlink(music.c_str()) == 0 && ::symlink("/", music.c_str()) == 0);
        CHECK(!has(all_bases(app), music) && !has(all_bases(app), "/"));
        AdminReply t3 = browse(json::object());
        CHECK(t3.result == "ok" && t3.data["label"] == "nas" && !leaks(t3));
        AdminReply sr = browse({{"dir_id", mid}});
        CHECK(sr.result == "refused" && !leaks(sr));

        // The plain folder back: a base again, its folder id unchanged.
        CHECK(::unlink(music.c_str()) == 0 && ::rename(away.c_str(), music.c_str()) == 0);
        CHECK(has(all_bases(app), music));
        CHECK(browse({{"dir_id", mid}}).result == "ok");
        s.svc->stop();
    }
    // Swapped while the Core was down (both roots: the one outside the bases and the one inside nas; small
    // targets, in case a scanner follows them).
    CHECK(::rename(music.c_str(), away.c_str()) == 0 && ::symlink(root.c_str(), music.c_str()) == 0);
    CHECK(::rename(inner.c_str(), (inner + ".real").c_str()) == 0 && ::symlink((root + "/secret").c_str(), inner.c_str()) == 0);
    {
        // The roots come back from settings.json (as the daemon starts: the scanner gets them first).
        Config cfg = env_cfg();
        cfg.config_dir = root + "/config";
        SettingsStore st(cfg.settings_json(), cfg);
        st.load();
        std::vector<std::string> init = RootsService::initial_roots(st);
        CHECK(init.size() == 2);
        // Start immediately on restart, with probes delayed an hour and periodic rescans off during browse.
        Rig rig(root + "/rig2", init, 3600, true);
        rig.scanner->set_rescan_interval_min(0);
        RootsOptions ro;
        ro.discover.bases = {root + "/nas"};
        ro.allowed_bases = {root + "/nas"};
        ro.auto_add = false;
        RootsService svc(*rig.scanner, *rig.ids, st, ro);
        CHECK(svc.list().size() == 2);
        RootsAdapter app(svc, *rig.scanner, "app");
        AdminEnv e;
        e.settings = &st;
        e.folders = &app;
        e.secret = Bytes(32, 5);
        e.host_type = "app";
        e.config_dir = cfg.config_dir;
        e.backup_dir = cfg.config_dir + "/backups";
        e.started_ms = now_unix_ms();
        AdminRpc rpc2(e);
        auto bases = all_bases(app);
        CHECK(!has(bases, music) && !has(bases, inner) && !has(bases, root) && !has(bases, root + "/secret"));
        AdminReply top = rpc2.handle(admin, "admin.folders.browse", json::object());
        CHECK(top.result == "ok" && top.data["label"] == "nas" && !leaks(top));
        AdminReply v = rpc2.handle(admin, "admin.folders.browse", {{"dir_id", child(top, "v")}});
        CHECK(v.result == "ok" && !leaks(v) && child(v, "jazz").empty());   // the link out of nas is never offered
        CHECK(wait_until([&] { return rig.idle(); }, 20000));
        svc.stop();
    }
    rm_rf(root);
}

// L1: two persisted roots that overlap only once resolved (one is a symlinked spelling of a folder below the other):
// the symlinked one is refused as moved, so no file is indexed twice.
static void test_overlap_after_resolve(const std::string& tmp) {
    std::string root = tmp + "/s15", nas = root + "/nas", a = nas + "/a", b = nas + "/b", cfgdir = root + "/config";
    write_wav(a + "/x.wav", 260);
    write_wav(a + "/sub/y.wav", 261);
    mkd(cfgdir);
    CHECK(::symlink((a + "/sub").c_str(), b.c_str()) == 0);
    Config cfg = env_cfg();
    cfg.config_dir = cfgdir;
    {
        std::ofstream f(cfg.settings_json());
        f << "{\"music_roots\":[{\"path\":\"" << a << "\",\"origin\":\"user\"},{\"path\":\"" << b << "\",\"origin\":\"user\"}]}\n";
    }
    SettingsStore st(cfg.settings_json(), cfg);
    st.load();
    std::vector<std::string> init = RootsService::initial_roots(st);
    CHECK(init.size() == 2 && init[0] == a && init[1] == b);
    {
        Rig rig(root + "/rig", init, 30, false);
        RootsOptions ro;
        ro.discover.bases = {nas};
        ro.allowed_bases = {nas};
        ro.auto_add = false;
        RootsService svc(*rig.scanner, *rig.ids, st, ro);
        rig.start();
        CHECK(wait_until([&] { return rig.tracks_of(a) == 2 && rig.idle() && rig.scanner->progress().passes_finished >= 1; }, 20000));
        CHECK(rig.tracks() == 2 && rig.tracks_of(b) == 0);   // two files, two rows
        std::map<std::string, RootInfo> by;
        for (auto& r : svc.list()) by[r.path] = r;
        CHECK(by.size() == 2 && by[a].state == "online" && by[b].state == "offline");
        svc.stop();
    }
    rm_rf(root);
}

// N3: a root swapped for a symlink in the middle of a walk: nothing of the other tree is committed.
static void test_swap_mid_walk(const std::string& tmp) {
    Svc s(tmp + "/s13");
    std::string music = s.nas + "/v/music", away = s.nas + "/v/music.real", outside = s.root + "/outside";
    const int n = 800;
    for (int i = 0; i < n; ++i) {
        char b[16];
        std::snprintf(b, sizeof b, "d%05d", i);
        write_wav(music + "/" + b + "/t.wav", i % 200);
        write_wav(outside + "/" + b + "/zz_outside.wav", (i + 1) % 200);
    }
    CHECK(s.svc->add(music) == RootResult::Ok);
    std::string id = s.rig->ids->root_id(music);
    int64_t seen_at_swap = 0;
    CHECK(wait_until([&] { auto p = s.rig->scanner->progress(); seen_at_swap = p.root_files_seen; return p.scanning && p.root_id == id && p.root_files_seen >= 20; }, 20000));
    CHECK(::rename(music.c_str(), away.c_str()) == 0 && ::symlink(outside.c_str(), music.c_str()) == 0);
    CHECK(wait_until([&] { return s.rig->idle() && s.rig->scanner->progress().passes_finished >= 1; }, 120000));
    int64_t outside_rows = s.rig->count("SELECT count(*) FROM tracks WHERE root_id=?1 AND CAST(rel_path AS TEXT) LIKE '%zz_outside%'", id);
    std::printf("swap mid-walk: %d dirs, %lld files seen at the swap, %lld rows from the outside tree, state %s\n", n, (long long)seen_at_swap,
                (long long)outside_rows, s.state_of(music).c_str());
    CHECK(seen_at_swap < n / 2);                       // the swap really came in the middle of the walk
    CHECK(outside_rows == 0);
    CHECK(s.rig->count("SELECT count(*) FROM tracks WHERE root_id=?1 AND status='online'", id) == 0);
    CHECK(s.state_of(music) == "offline");
    rm_rf(tmp + "/s13");
}

// `busy` for a folder that is taken out: nothing was changed, whether the library or settings.json cannot be written.
static void test_remove_refused(const std::string& tmp) {
    struct Store : RootsStore {
        RootsState saved;
        int left = 1000;   // saves that still work
        bool roots_locked() const override { return false; }
        std::vector<std::string> env_roots() const override { return {}; }
        RootsState load_roots() const override { return saved; }
        bool save_roots(const RootsState& s) override { if (left-- <= 0) return false; saved = s; return true; }
    } store;
    std::string a = tmp + "/refused/a", b = tmp + "/refused/b";
    write_wav(a + "/1.wav", 90);
    write_wav(b + "/2.wav", 91);
    store.saved.configured = true;
    store.saved.roots = {{a, "auto"}, {b, "user"}};
    Rig rig(tmp + "/refused/rig", {a, b});
    RootsService svc(*rig.scanner, *rig.ids, store, RootsOptions::for_host("headless"));
    RootsAdapter ad(svc, *rig.scanner, "headless");
    CHECK(wait_until([&] { return rig.tracks() == 2 && rig.idle(); }, 20000));
    const std::string id = rig.ids->root_id(a);
    auto as_before = [&] {
        auto l = ad.list();
        auto r = std::find_if(l.begin(), l.end(), [&](const FolderRoot& f) { return f.path == a; });
        return rig.tracks() == 2 && l.size() == 2 && r != l.end() && r->auto_added && r->state == "online" && store.saved.roots.size() == 2 && store.saved.dismissed.empty();
    };
    int64_t n = -1;
    sqlite3_commit_hook(rig.db.raw(), [](void*) { return 1; }, nullptr);        // the disk of the library is full
    CHECK(ad.remove(id, n) == "busy" && n == 0 && as_before());
    sqlite3_commit_hook(rig.db.raw(), nullptr, nullptr);
    store.left = 0;                                                               // settings.json cannot be written
    CHECK(ad.remove(id, n) == "busy" && n == 0 && as_before());
    store.left = 1;                                                               // ... from one moment to the next
    CHECK(ad.remove(id, n) == "busy" && ad.list().size() == 2 && store.saved.roots.size() == 2);
    CHECK(wait_until([&] { return rig.idle() && as_before(); }, 20000));          // it is scanned again
    store.left = 1000;
    CHECK(ad.remove(id, n) == "" && n == 1 && rig.tracks() == 1 && ad.list().size() == 1 && store.saved.roots.size() == 1 && store.saved.dismissed == std::vector<std::string>{a});
    std::string again;
    bool started = false;
    CHECK(ad.add(a, false, again, started) == "" && again == id && store.saved.roots.size() == 2);
    CHECK(wait_until([&] { return rig.tracks() == 2 && rig.idle(); }, 20000));
    rm_rf(tmp + "/refused");
}

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: %s <fidenne-scan-worker>\n", argv[0]); return 2; }
    g_worker = argv[1];
    std::string mode = argc > 2 ? argv[2] : "all";   // fast | big (200k-directory tree, slow to generate) | all
    clear_env();
    log::init("", false);
    std::string tmp = make_tmp();
    CHECK(!tmp.empty());
    if (tmp.empty()) return 1;
    if (mode != "big") {
        test_names();
        test_discovery(tmp);
        test_unreadable(tmp);
        test_events();
        test_events_restrict();
        test_events_demotion();
        test_events_presence();
        test_events_threads();
#ifdef FIDENNE_TEST_HOOKS
        test_stop_during_hang(tmp);
        test_scan_on_battery(tmp);
#endif
        test_slow_event_reader(tmp);
        test_service(tmp);
        test_remove_during_scan(tmp);
        test_unreadable_inside_root(tmp);
        test_root_swap(tmp);
        test_remove_latency(tmp);
        test_album_names(tmp);
        test_states(tmp);
        test_moved_root_no_loop(tmp);
        test_noncanonical_roots(tmp);
        test_restart_swap(tmp);
        test_overlap_after_resolve(tmp);
        test_swap_mid_walk(tmp);
        test_hung_mount(tmp);
        test_misc(tmp);
        test_first_run_rules(tmp);
        test_locked(tmp);
        test_settings_roots(tmp);
        test_unstorable_names(tmp);
        test_worker_wrong_types(tmp);
        test_adapter(tmp);
        test_folder_reasons(tmp);
        test_unreadable_counts(tmp);
        test_rescan_interval(tmp);
        test_scanner_wakes(tmp);
        test_app_swap(tmp);
        test_remove_refused(tmp);
    }
    if (mode != "fast") test_big_tree(tmp);
    rm_rf(tmp);
    std::printf("roots tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
