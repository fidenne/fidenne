// SPDX-License-Identifier: Apache-2.0
// Track ids and playlist entries across scans: a moved, renamed or absent file keeps its id and its entries
// (card core-playlist-keep-1222). Real scanner and real scan worker on fixture files; nothing here touches the network.
// Usage: fidenne-playlist-keep-tests <fidenne-scan-worker> [name of one test]
#include "common/log.hpp"
#include "common/util.hpp"
#include "core/media.hpp"
#include "library/db.hpp"
#include "library/library.hpp"
#include "library/scanner.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace fidenne;
namespace fs = std::filesystem;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static std::string g_worker;

static void mkd(const std::string& p) { mkdirs(p, 0755); }
static std::string parent(const std::string& p) { return p.substr(0, p.rfind('/')); }
static void mv(const std::string& a, const std::string& b) {
    mkd(parent(b));
    if (::rename(a.c_str(), b.c_str()) != 0) { ++g_fail; std::printf("FAIL rename %s\n", a.c_str()); }
}
static void rm(const std::string& p) { std::error_code ec; fs::remove_all(p, ec); }
static void cp(const std::string& a, const std::string& b) {
    mkd(parent(b));
    std::ifstream i(a, std::ios::binary);
    std::ofstream o(b, std::ios::binary);
    o << i.rdbuf();
}

struct Song {
    int salt = 0;                  // the audio: another salt is another recording
    std::string title, artist;     // empty = no tags in the file
    uint32_t frames = 2205;
    bool silent = false;
};
// 16-bit stereo WAV with an optional LIST/INFO chunk in front of the audio.
static void song(const std::string& path, const Song& s) {
    mkd(parent(path));
    std::string info, h, z(s.frames * 4, '\0');
    auto le32 = [](std::string& o, uint32_t v) { for (int i = 0; i < 4; ++i) o.push_back(char(v >> (8 * i))); };
    auto le16 = [](std::string& o, uint16_t v) { o.push_back(char(v)); o.push_back(char(v >> 8)); };
    auto tag = [&](const char* id, const std::string& v) {
        if (v.empty()) return;
        std::string b = v + '\0';
        if (b.size() & 1) b.push_back('\0');
        info += id; le32(info, uint32_t(b.size())); info += b;
    };
    tag("INAM", s.title); tag("IART", s.artist);
    std::string list;
    if (!info.empty()) { list = "LIST"; le32(list, uint32_t(info.size() + 4)); list += "INFO" + info; }
    if (!s.silent) {
        uint32_t x = 2463534242u + uint32_t(s.salt) * 7919u;
        for (auto& c : z) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; c = char(x); }
    }
    h += "RIFF"; le32(h, uint32_t(36 + list.size() + z.size())); h += "WAVEfmt "; le32(h, 16); le16(h, 1); le16(h, 2);
    le32(h, 44100); le32(h, 44100 * 4); le16(h, 4); le16(h, 16);
    h += list + "data"; le32(h, uint32_t(z.size()));
    std::ofstream f(path, std::ios::binary);
    f << h << z;
}

// MPEG-1 layer III, 128 kbit/s, 44.1 kHz, frames of 417 bytes, no tags. Outside of [quiet_from, quiet_to) and [quiet2, frames)
// the audio is noise of this salt, inside it is what LAME writes for silence: the same frame again and again.
static void mp3_cbr(const std::string& path, int salt, int frames, int quiet_from, int quiet_to, int quiet2) {
    mkd(parent(path));
    std::string all, quiet(32, '\0');
    quiet += "LAME3.100";
    quiet.resize(413, '\x55');
    uint32_t x = 2463534242u + uint32_t(salt) * 7919u;
    for (int i = 0; i < frames; ++i) {
        all += "\xFF\xFB\x90\x64";
        if ((i >= quiet_from && i < quiet_to) || i >= quiet2) { all += quiet; continue; }
        for (int k = 0; k < 413; ++k) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; all.push_back(char(x)); }
    }
    std::ofstream(path, std::ios::binary) << all;
}

// One library on disk with its scanner. reopen() is a restart of the Core on the same database.
struct Lib {
    std::string dir;
    std::vector<std::string> roots;
    std::vector<uint8_t> secret = random_bytes(32);
    std::mutex mu;
    std::unique_ptr<Db> db;
    std::unique_ptr<Ids> ids;
    std::unique_ptr<WorkerClient> worker;
    std::unique_ptr<ArtCache> art;
    std::unique_ptr<Scanner> scanner;
    std::unique_ptr<Library> lib;
    LibraryOpenReport rep;

    explicit Lib(const std::string& d, std::vector<std::string> names = {"music"}) : dir(d) {
        for (auto& n : names) { roots.push_back(dir + "/" + n); mkd(roots.back()); }
        open();
    }
    ~Lib() { close(); rm(dir); }
    void open() {
        mkd(dir + "/backups");
        db = std::make_unique<Db>();
        open_library_db(*db, dir + "/library.db", dir + "/backups", rep);
        ids = std::make_unique<Ids>(secret);
        art = std::make_unique<ArtCache>(*db, mu, dir + "/art", int64_t(16) << 20);
        replace_scanner(g_worker);
        lib = std::make_unique<Library>(*db, mu);
    }
    void replace_scanner(const std::string& program, int timeout = 5) {
        scanner.reset();   // stop cancels this worker permanently; keep it alive until then
        worker = std::make_unique<WorkerClient>(program);
        scanner = std::make_unique<Scanner>(*db, mu, *ids, *worker, *art, roots, timeout);
    }
    void close() { scanner.reset(); lib.reset(); art.reset(); worker.reset(); ids.reset(); if (db) db->close(); db.reset(); }
    std::string at(const std::string& rel, size_t root = 0) const { return roots[root] + "/" + rel; }
    void scan() { scanner->scan_all(); }

    std::string q(const std::string& sql, const std::string& arg = "") {
        std::lock_guard<std::mutex> g(mu);
        Stmt s = db->prep(sql.c_str());
        if (!arg.empty()) s.bind(1, arg);
        return s.step() ? s.text(0) : "";
    }
    // The id of the song that is at this place now, "" when none is.
    std::string id(const std::string& rel, size_t root = 0) {
        std::lock_guard<std::mutex> g(mu);
        Stmt s = db->prep("SELECT track_id FROM tracks WHERE root_id=?1 AND rel_path=?2 AND status='online'");
        s.bind(1, ids->root_id(roots[root])).bind_blob(2, rel.data(), rel.size());
        return s.step() ? s.text(0) : "";
    }
    std::string status(const std::string& tid) { auto t = lib->track(tid); return t ? t->status : "(no such track)"; }
    std::string title(const std::string& tid) {
        auto t = lib->track(tid);
        return t ? lib->track_json(*t).value("title", "") : "";
    }
    int online() { return std::atoi(q("SELECT count(*) FROM tracks WHERE status='online'").c_str()); }

    std::string playlist(const std::vector<std::string>& tracks) {
        std::string code;
        auto p = lib->playlist_create("P", code);
        for (auto& t : tracks) CHECK(lib->playlist_mutate(*p, "add", t, -1, code));
        return *p;
    }
    std::vector<std::string> entries(const std::string& pid) {
        std::vector<std::string> out;
        std::lock_guard<std::mutex> g(mu);
        Stmt s = db->prep("SELECT track_id FROM playlist_items WHERE playlist_id=?1 ORDER BY position");
        s.bind(1, pid);
        while (s.step()) out.push_back(s.text(0));
        return out;
    }
    std::set<std::string> listed() {   // what a client sees when it reads the whole list
        std::set<std::string> out;
        std::string code;
        auto r = lib->browse("recent", "", "", 100, code);
        if (r) for (auto& i : (*r)["items"]) out.insert(i["track_id"].get<std::string>());
        return out;
    }
};
using Ids_ = std::vector<std::string>;

static void test_move_and_rename(const std::string& tmp) {
    Lib l(tmp + "/move");
    song(l.at("a.wav"), {1, "Alpha", "One"});
    song(l.at("b.wav"), {2, "Beta", "One"});
    l.scan();
    std::string a = l.id("a.wav"), b = l.id("b.wav"), p = l.playlist({a, b, a});
    CHECK(!a.empty() && !b.empty() && a != b);
    mv(l.at("a.wav"), l.at("sub/deep/a.wav"));                                     // move
    l.scan();
    CHECK(l.entries(p) == (Ids_{a, b, a}) && l.id("sub/deep/a.wav") == a && l.online() == 2);
    mv(l.at("sub/deep/a.wav"), l.at("sub/deep/renamed.wav"));                      // rename
    l.scan();
    CHECK(l.entries(p) == (Ids_{a, b, a}) && l.id("sub/deep/renamed.wav") == a);
    mv(l.at("sub/deep/renamed.wav"), l.at("a.wav"));                               // rename back
    l.scan();
    CHECK(l.entries(p) == (Ids_{a, b, a}) && l.id("a.wav") == a && l.id("b.wav") == b && l.online() == 2);
    mv(l.at("a.wav"), l.at("new.wav"));                                            // move and new tags at the same time
    song(l.at("new.wav"), {1, "Alpha (Remastered title)", "Somebody else"});
    l.scan();
    CHECK(l.id("new.wav") == a && l.title(a) == "Alpha (Remastered title)" && l.entries(p) == (Ids_{a, b, a}));
    mkd(l.at("Album"));                                                            // a whole folder
    mv(l.at("new.wav"), l.at("Album/1.wav"));
    mv(l.at("b.wav"), l.at("Album/2.wav"));
    l.scan();
    mv(l.at("Album"), l.at("Artist/Album"));
    l.scan();
    CHECK(l.id("Artist/Album/1.wav") == a && l.id("Artist/Album/2.wav") == b && l.entries(p) == (Ids_{a, b, a}));
    CHECK(l.listed() == (std::set<std::string>{a, b}));
}

static void test_missing(const std::string& tmp) {
    Lib l(tmp + "/missing");
    song(l.at("a.wav"), {1, "Alpha", "One"});
    song(l.at("b.wav"), {2, "Beta", "Two"});
    l.scan();
    std::string a = l.id("a.wav"), b = l.id("b.wav"), p = l.playlist({a, b}), code;
    mv(l.at("a.wav"), l.dir + "/elsewhere.wav");
    l.scan();
    CHECK(l.entries(p) == (Ids_{a, b}));
    CHECK(l.status(a) == "missing" && l.title(a) == "Alpha");
    CHECK(l.listed() == (std::set<std::string>{b}));                               // the library no longer offers it
    auto s = l.lib->search("Alpha", 10, code);
    CHECK(s && (*s)["tracks"].empty() && (*s)["albums"].empty());
    CHECK(l.lib->health_summary()["tracks"] == json({{"online", 1}, {"offline", 0}, {"corrupt", 0}}) && l.lib->track_count() == 1);
    if (auto t = l.lib->track(a)) {
        CHECK(decide_tier(*t, "original", "windows", 0).code == "not_found" && !decide_tier(*t, "original", "windows", 0).accepted);
        CHECK(tiers_json(*t, "windows")["original"] == "not_found");
    }
    l.scan();                                                                      // it stays so
    CHECK(l.entries(p) == (Ids_{a, b}) && l.status(a) == "missing");
    CHECK(l.lib->playlist_mutate(p, "move", a, 1, code) && l.entries(p) == (Ids_{b, a}));   // and can be moved like any entry
    l.close(); l.open(); l.scan();                                                 // a restart changes nothing
    CHECK(l.entries(p) == (Ids_{b, a}) && l.status(a) == "missing");
    mv(l.dir + "/elsewhere.wav", l.at("a.wav"));                                   // back at the same place
    l.scan();
    CHECK(l.status(a) == "online" && l.id("a.wav") == a && l.listed().size() == 2);
    mv(l.at("a.wav"), l.dir + "/elsewhere.wav");
    l.scan();
    mv(l.dir + "/elsewhere.wav", l.at("other/place.wav"));                         // back at another place
    l.scan();
    CHECK(l.id("other/place.wav") == a && l.entries(p) == (Ids_{b, a}));
    rm(l.at("other/place.wav"));
    l.scan();
    CHECK(l.lib->playlist_mutate(p, "remove", a, 1, code) && l.entries(p) == (Ids_{b}));    // only the person removes an entry
    l.scan();
    CHECK(l.entries(p) == (Ids_{b}));
}

static void test_copies(const std::string& tmp) {
    Lib l(tmp + "/copies");
    song(l.at("m/a.wav"), {1, "Alpha", "One"});
    l.scan();
    std::string a = l.id("m/a.wav"), p = l.playlist({a});
    cp(l.at("m/a.wav"), l.at("a first.wav"));                                      // a copy, not a move; walked before and after it
    cp(l.at("m/a.wav"), l.at("z/a last.wav"));
    l.scan();
    std::string c1 = l.id("a first.wav"), c2 = l.id("z/a last.wav");
    CHECK(l.id("m/a.wav") == a && !c1.empty() && !c2.empty() && c1 != a && c2 != a && c1 != c2);
    rm(l.at("m/a.wav"));                                                           // the copies were there already: none takes the id
    l.scan();
    CHECK(l.id("a first.wav") == c1 && l.id("z/a last.wav") == c2 && l.status(a) == "missing" && l.entries(p) == (Ids_{a}));
    rm(l.at("a first.wav")); rm(l.at("z"));
    l.scan();
    // Two equal files, each in a list of its own, both moved in one scan: each keeps its own id.
    song(l.at("x/1.wav"), {5, "Twin", "T"});
    cp(l.at("x/1.wav"), l.at("y/2.wav"));
    l.scan();
    std::string x = l.id("x/1.wav"), y = l.id("y/2.wav"), px = l.playlist({x}), py = l.playlist({y});
    CHECK(!x.empty() && !y.empty() && x != y);
    mv(l.at("x"), l.at("moved/x")); mv(l.at("y"), l.at("moved/y"));
    l.scan();
    CHECK(l.id("moved/x/1.wav") == x && l.id("moved/y/2.wav") == y && l.entries(px) == (Ids_{x}) && l.entries(py) == (Ids_{y}));
    // One recording on two albums, both moved to names that say nothing: the tags tell which is which.
    song(l.at("p/1.wav"), {6, "Hit", "Single"});
    song(l.at("p/2.wav"), {6, "Hit", "Best of"});
    l.scan();
    std::string h1 = l.id("p/1.wav"), h2 = l.id("p/2.wav");
    CHECK(!h1.empty() && !h2.empty() && h1 != h2);
    mv(l.at("p/1.wav"), l.at("r/2.wav")); mv(l.at("p/2.wav"), l.at("r/1.wav"));
    l.scan();
    CHECK(l.id("r/2.wav") == h1 && l.id("r/1.wav") == h2);
    // One vanished, two equal ones turn up: exactly one takes the id.
    rm(l.at("moved/y"));
    l.scan();
    mv(l.at("moved/x/1.wav"), l.at("n1.wav"));
    cp(l.at("n1.wav"), l.at("n2.wav"));
    cp(l.at("n1.wav"), l.at("n3.wav"));
    l.scan();
    std::set<std::string> now = {l.id("n1.wav"), l.id("n2.wav"), l.id("n3.wav")};
    CHECK(now.size() == 3 && !now.count("") && now.count(x) == 1 && now.count(y) == 1);
}

// A copy that was thrown away must not come back in the place of the song that is in the playlist.
static void test_thrown_away_copy(const std::string& tmp) {
    Lib l(tmp + "/thrown");
    song(l.at("a/s.wav"), {21, "Song", "Art"});
    song(l.at("other.wav"), {22, "Other", "Art"});                                 // an empty folder would be a drive that is away
    l.scan();
    std::string a = l.id("a/s.wav"), p = l.playlist({a});
    cp(l.at("a/s.wav"), l.at("b/s.wav"));
    l.scan();
    std::string b = l.id("b/s.wav");
    CHECK(!a.empty() && !b.empty() && a != b);
    rm(l.at("b/s.wav"));
    l.scan();
    CHECK(l.status(b) == "missing" && l.id("a/s.wav") == a);
    mv(l.at("a/s.wav"), l.at("new/b/s.wav"));                                      // the path speaks for the copy
    l.scan();
    CHECK(l.id("new/b/s.wav") == a && l.status(b) == "missing");
    mv(l.at("new/b/s.wav"), l.at("b/s.wav"));                                      // to exactly the place the copy had
    l.scan();
    CHECK(l.id("b/s.wav") == a && l.status(a) == "online" && l.status(b) == "missing" && l.entries(p) == (Ids_{a}));
    l.scan();
    CHECK(l.id("b/s.wav") == a && l.online() == 2);
    // The copy itself comes back at its own place: it is the copy.
    cp(l.at("b/s.wav"), l.at("d/s.wav"));
    l.scan();
    std::string d = l.id("d/s.wav");
    CHECK(!d.empty() && d != a);
    mv(l.at("d/s.wav"), tmp + "/aside.wav");
    l.scan();
    CHECK(l.status(d) == "missing");
    mv(tmp + "/aside.wav", l.at("d/s.wav"));
    l.scan();
    CHECK(l.id("d/s.wav") == d && l.id("b/s.wav") == a && l.online() == 3);
    // Both gone, one file at the copy's own place: the copy. At a new place: the one in the playlist, also when its tags were edited.
    song(l.at("b/s.wav"), {21, "Song (edited)", "Art"});
    l.scan();
    CHECK(l.id("b/s.wav") == a);
    rm(l.at("b/s.wav")); mv(l.at("d/s.wav"), tmp + "/aside.wav");
    l.scan();
    CHECK(l.status(a) == "missing" && l.status(d) == "missing");
    cp(tmp + "/aside.wav", l.at("d/s.wav"));
    l.scan();
    CHECK(l.id("d/s.wav") == d && l.status(a) == "missing");
    rm(l.at("d/s.wav"));
    l.scan();
    mv(tmp + "/aside.wav", l.at("e/s.wav"));
    l.scan();
    CHECK(l.id("e/s.wav") == a && l.entries(p) == (Ids_{a}));
}

// The same with two folders: the discarded copy is known at once, the song that left the other folder only later.
static void test_thrown_away_copy_two_roots(const std::string& tmp) {
    for (int from : {0, 1}) {
        Lib l(tmp + "/thrown2-" + std::to_string(from), {"one", "two"});
        const int to = 1 - from;
        song(l.at("other.wav", 0), {52, "Other", "Art"});
        song(l.at("other.wav", 1), {53, "Other 2", "Art"});
        song(l.at("a/s.wav", from), {51, "Song", "Art"});
        l.scan();
        std::string a = l.id("a/s.wav", from), p = l.playlist({a});
        cp(l.at("a/s.wav", from), l.at("b/s.wav", to));
        l.scan();
        std::string b = l.id("b/s.wav", to);
        rm(l.at("b/s.wav", to));
        l.scan();
        CHECK(!a.empty() && !b.empty() && a != b && l.status(b) == "missing");
        mv(l.at("a/s.wav", from), l.at("new/b/s.wav", to));
        l.scan();
        CHECK(l.id("new/b/s.wav", to) == a && l.status(b) == "missing" && l.entries(p) == (Ids_{a}));
    }
}

// Very many equal files: no look at every copy for every copy, and still one id each.
static void test_crowd(const std::string& tmp) {
    Lib l(tmp + "/crowd", {"disk", "usb"});
    const int n = 300;
    song(l.at("other.wav"), {41, "Other", "Art"});
    song(l.at("in/0.wav"), {40, "Tone", "Art"});
    for (int i = 1; i < n; ++i) cp(l.at("in/0.wav"), l.at("in/" + std::to_string(i) + ".wav"));
    l.scan();
    CHECK(l.online() == n + 1);
    std::set<std::string> before, after;
    for (int i = 0; i < n; ++i) before.insert(l.id("in/" + std::to_string(i) + ".wav"));
    CHECK(int(before.size()) == n && !before.count(""));
    std::string s = l.id("in/250.wav"), p = l.playlist({s});
    mv(l.at("in/250.wav"), l.at("alone/tone.wav"));                                // one of them moves
    l.scan();
    CHECK(l.id("alone/tone.wav") == s && l.online() == n + 1);
    mv(l.at("in"), l.at("moved"));                                                 // the rest moves
    l.scan();
    for (int i = 0; i < n; ++i) if (i != 250) after.insert(l.id("moved/" + std::to_string(i) + ".wav"));
    after.insert(l.id("alone/tone.wav"));
    CHECK(after == before && l.online() == n + 1 && l.entries(p) == (Ids_{s}));
    song(l.at("keep.wav", 1), {42, "Keep", "Art"});
    l.scan();
    mv(l.at("alone/tone.wav"), l.at("tone.wav", 1));                               // to a folder that is walked at another time
    l.scan();
    CHECK(l.id("tone.wav", 1) == s && l.online() == n + 2);
    mv(l.at("tone.wav", 1), l.at("tone.wav"));
    l.scan();
    CHECK(l.id("tone.wav") == s && l.online() == n + 2 && l.entries(p) == (Ids_{s}));
}

// A copy of a song whose drive is away waits for two passes, then it gets an id of its own (decided in C-SCANFIX part 3).
static void test_drive_away(const std::string& tmp) {
    Lib l(tmp + "/drive", {"usb", "disk"});
    l.scanner->set_retry_ms(0, 0);                                                 // every pass counts, also right after another
    song(l.at("Artist/a.wav"), {1, "Alpha", "One"});
    song(l.at("b.wav"), {2, "Beta", "One"});
    song(l.at("keep.wav", 1), {3, "Gamma", "One"});
    l.scan();
    std::string a = l.id("Artist/a.wav"), b = l.id("b.wav"), k = l.id("keep.wav", 1), p = l.playlist({a, k, b});
    mv(l.roots[0], l.dir + "/away");                                               // unplugged: the folder is gone
    cp(l.dir + "/away/Artist/a.wav", l.at("copy.wav", 1));
    song(l.at("unique.wav", 1), {4, "Delta", "One"});                              // no song of the drive: it does not wait
    const auto complete = l.scanner->status_json()["last_scan_ms"];
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    for (int i = 0; i < 2; ++i) {
        l.scan();
        CHECK(l.id("copy.wav", 1).empty() && !l.id("unique.wav", 1).empty() && l.status(a) == "offline" && l.entries(p) == (Ids_{a, k, b}));
        CHECK(l.q("SELECT count(*) FROM tracks") == "4" && l.scanner->status_json()["last_scan_ms"] == complete);   // it is not up to date
    }
    l.scan();
    CHECK(l.entries(p) == (Ids_{a, k, b}) && l.status(a) == "offline" && l.status(b) == "offline");
    std::string c = l.id("copy.wav", 1);
    CHECK(!c.empty() && c != a);                                                   // away is not vanished: the copy gets an id of its own
    mkd(l.roots[0]);                                                               // the mount point is there and empty
    l.scan();
    CHECK(l.entries(p) == (Ids_{a, k, b}) && l.status(a) == "offline");
    song(l.at("stray.wav"), {9, "Stray", "S"});                                    // somebody wrote into the empty mount point
    l.scan();
    CHECK(l.entries(p) == (Ids_{a, k, b}) && l.title(a) == "Alpha" && l.title(b) == "Beta");
    rm(l.roots[0]);
    mv(l.dir + "/away", l.roots[0]);
    l.scan();
    CHECK(l.id("Artist/a.wav") == a && l.id("b.wav") == b && l.id("copy.wav", 1) == c && l.entries(p) == (Ids_{a, k, b}));
    mv(l.at("Artist"), l.dir + "/away");                                           // a drive mounted below the root
    mkd(l.at("Artist"));
    l.scan();
    CHECK(l.entries(p) == (Ids_{a, k, b}) && l.status(a) == "missing" && l.id("b.wav") == b);
    rm(l.at("Artist"));
    mv(l.dir + "/away", l.at("Artist"));
    l.scan();
    CHECK(l.id("Artist/a.wav") == a && l.entries(p) == (Ids_{a, k, b}));
}

static void test_other_root(const std::string& tmp) {
    for (int order = 0; order < 2; ++order) {   // the new place is walked before / after the old one
        Lib l(tmp + "/roots" + std::to_string(order), {"one", "two"});
        size_t from = order ? 0 : 1, to = order ? 1 : 0;
        for (int i = 0; i < 5; ++i) song(l.at("s" + std::to_string(i) + ".wav", from), {i, "S" + std::to_string(i), "A"});
        song(l.at("stay.wav", from), {50, "Stay", "A"});
        song(l.at("there.wav", to), {51, "There", "A"});
        l.scan();
        Ids_ want;
        for (int i = 0; i < 5; ++i) want.push_back(l.id("s" + std::to_string(i) + ".wav", from));
        std::string p = l.playlist(want);
        for (int i = 0; i < 5; ++i) mv(l.at("s" + std::to_string(i) + ".wav", from), l.at("in/t" + std::to_string(i) + ".wav", to));
        l.scan();
        CHECK(l.entries(p) == want && l.online() == 7);
        for (int i = 0; i < 5; ++i) CHECK(l.id("in/t" + std::to_string(i) + ".wav", to) == want[size_t(i)]);
    }
    // A folder taken out of the library and added again, at the same or at another path.
    Lib l(tmp + "/readd", {"one"});
    song(l.at("a.wav"), {1, "Alpha", "One"});
    l.scan();
    std::string a = l.id("a.wav"), p = l.playlist({a}), one = l.roots[0], two = l.dir + "/two";
    CHECK(l.scanner->remove_root(one) == 1 && l.entries(p) == (Ids_{a}) && l.status(a) == "missing" && l.listed().empty());
    CHECK(l.scanner->add_root(one));
    l.scan();
    CHECK(l.id("a.wav") == a);
    CHECK(l.scanner->remove_root(one) == 1);
    mv(one, two);
    l.roots[0] = two;
    CHECK(l.scanner->add_root(two));
    l.scan();
    CHECK(l.id("a.wav") == a && l.entries(p) == (Ids_{a}));
}

static void test_same_place(const std::string& tmp) {
    Lib l(tmp + "/place");
    song(l.at("a.wav"), {1, "Alpha", "One"});
    song(l.at("b.wav"), {2, "Beta", "Two"});
    song(l.at("c.wav"), {3, "Gamma", "Three"});
    l.scan();
    std::string a = l.id("a.wav"), b = l.id("b.wav"), c = l.id("c.wav"), p = l.playlist({a, b, c});
    song(l.at("a.wav"), {1, "Alpha 2", "One"});                                    // only the tags
    l.scan();
    CHECK(l.id("a.wav") == a && l.title(a) == "Alpha 2");
    song(l.at("a.wav"), {11, "Alpha 2", "One"});                                   // only the audio (a better rip)
    l.scan();
    CHECK(l.id("a.wav") == a);
    song(l.at("a.wav"), {12, "Another song", "Else"});                             // both: another song
    l.scan();
    std::string n = l.id("a.wav");
    CHECK(!n.empty() && n != a && l.status(a) == "missing" && l.title(a) == "Alpha 2" && l.entries(p) == (Ids_{a, b, c}));
    song(l.at("back.wav"), {11, "Alpha 2", "One"});                                // the old one turns up again
    l.scan();
    CHECK(l.id("back.wav") == a && l.id("a.wav") == n);
    mv(l.at("b.wav"), l.at("t"));                                                  // two files swap their names
    mv(l.at("c.wav"), l.at("b.wav"));
    mv(l.at("t"), l.at("c.wav"));
    l.scan();
    CHECK(l.id("c.wav") == b && l.id("b.wav") == c && l.entries(p) == (Ids_{a, b, c}));
    mv(l.at("c.wav"), l.at("d.wav"));                                              // a chain: c -> d, b -> c
    mv(l.at("b.wav"), l.at("c.wav"));
    l.scan();
    CHECK(l.id("d.wav") == b && l.id("c.wav") == c && l.online() == 4);
    song(l.at("d.wav"), {14, "Beta", ""});                                         // another copy whose artist tag is empty
    l.scan();
    CHECK(l.id("d.wav") == b);
    // Files without tags that pass through the same name again and again.
    std::set<std::string> ids;
    for (int i = 0; i < 9; ++i) {
        song(l.at("inbox/track.wav"), {100 + i, "", ""});
        if (i % 2) l.scan();
        if (i % 2) ids.insert(l.id("inbox/track.wav"));
        mv(l.at("inbox/track.wav"), l.at("sorted/" + std::to_string(i) + ".wav"));
        l.scan();
        ids.insert(l.id("sorted/" + std::to_string(i) + ".wav"));
    }
    CHECK(ids.size() == 9 && !ids.count("") && l.online() == 13);
    // Moved away and replaced by another one between two scans, both without tags.
    song(l.at("inbox/track.wav"), {200, "", ""});
    l.scan();
    std::string t = l.id("inbox/track.wav");
    mv(l.at("inbox/track.wav"), l.at("a sorted/200.wav"));
    song(l.at("inbox/track.wav"), {201, "", ""});
    l.scan();
    CHECK(l.id("a sorted/200.wav") == t && !l.id("inbox/track.wav").empty() && l.id("inbox/track.wav") != t);
    // A copy that is still being written during the first scan; the original is deleted when it is complete.
    std::string big = l.at("big.wav");
    song(big, {300, "Big", "B", 400000});
    l.scan();
    std::string g = l.id("big.wav"), pg = l.playlist({g});
    song(l.at("copying.wav"), {300, "Big", "B", 200000});
    l.scan();
    CHECK(l.id("big.wav") == g && l.id("copying.wav") != g);
    mv(big, l.at("copying.wav"));
    l.scan();
    CHECK(l.id("copying.wav") == g && l.entries(pg) == (Ids_{g}));
}

// A file that cannot be read at its new place at first (still being copied, no permission) gets its id when it can.
static void test_unreadable_at_first(const std::string& tmp) {
    Lib l(tmp + "/later");
    song(l.at("a.wav"), {1, "Alpha", "One"});
    l.scan();
    std::string a = l.id("a.wav"), p = l.playlist({a});
    std::ofstream(l.at("b.wav"), std::ios::binary) << "RIFF....WAVEfmt";
    l.scan();
    CHECK(l.id("a.wav") == a && l.id("b.wav").empty() && l.online() == 1);
    mv(l.at("a.wav"), l.at("b.wav"));
    l.scan();
    CHECK(l.id("b.wav") == a && l.entries(p) == (Ids_{a}) && l.q("SELECT count(*) FROM tracks") == "1");
    std::ofstream(l.at("c.wav"), std::ios::binary) << "RIFF....WAVEfmt";
    l.scan();
    song(l.at("c.wav"), {3, "Gamma", "One"});
    l.scan();
    CHECK(!l.id("c.wav").empty() && l.id("c.wav") != a && l.online() == 2);
    if (::geteuid() != 0) {   // moved to a place without permission; it is given later (which leaves the time stamp as it is)
        mv(l.at("b.wav"), l.at("d.wav"));
        ::chmod(l.at("d.wav").c_str(), 0);
        l.scan();
        CHECK(l.status(a) == "missing" && l.entries(p) == (Ids_{a}));
        ::chmod(l.at("d.wav").c_str(), 0644);
        l.scan();
        CHECK(l.id("d.wav") == a && l.online() == 2);
    }
}

// Files that move while the walk is running: whatever the walk happened to see, afterwards every id is where its song is.
static void test_moving_while_scanning(const std::string& tmp) {
    Lib l(tmp + "/busy", {"one", "two"});
    const int n = 240;
    std::vector<std::string> place;
    auto where = [&](int i, int k) { return l.at(std::string(1, char('a' + k % 5)) + "/" + std::to_string(k % 3) + "/" + std::to_string(i) + ".wav", size_t(k % 2)); };
    std::vector<int> now(n, 0);
    for (int i = 0; i < n; ++i) { now[size_t(i)] = i; song(where(i, i), {i, "T" + std::to_string(i), "A", 500}); }
    l.scan();
    Ids_ want;
    auto id_at = [&](int i) { int k = now[size_t(i)]; return l.id(where(i, k).substr(l.roots[size_t(k % 2)].size() + 1), size_t(k % 2)); };
    for (int i = 0; i < n; ++i) want.push_back(id_at(i));
    std::string p = l.playlist(want);
    CHECK(std::set<std::string>(want.begin(), want.end()).size() == size_t(n) && !want[0].empty());
    unsigned x = 12345;
    int moves = 0;
    for (int round = 0; round < 12; ++round) {
        std::atomic<bool> done{false};
        std::thread t([&] { l.scan(); done = true; });
        while (!done) {
            x = x * 1103515245u + 12345u;
            int i = int((x >> 8) % unsigned(n)), k = int((x >> 4) % 30u);
            if (where(i, k) != where(i, now[size_t(i)])) { mv(where(i, now[size_t(i)]), where(i, k)); now[size_t(i)] = k; ++moves; }
            std::this_thread::sleep_for(std::chrono::microseconds(150));
        }
        t.join();
        CHECK(l.entries(p) == want);
    }
    l.scan();
    int same = 0;
    for (int i = 0; i < n; ++i) {
        if (id_at(i) == want[size_t(i)]) { ++same; continue; }
        int k = now[size_t(i)];   // what the index holds of this song
        std::printf("   song %d is at %s, want %s\n", i, where(i, k).c_str(), want[size_t(i)].c_str());
        std::lock_guard<std::mutex> g(l.mu);
        Stmt q = l.db->prep("SELECT track_id, root_id, rel_path, status, scan_gen, mtime_ns, codec FROM tracks WHERE title=?1 OR track_id=?2 OR rel_path=?3");
        std::string rel = where(i, k).substr(l.roots[size_t(k % 2)].size() + 1);
        q.bind(1, "T" + std::to_string(i)).bind(2, want[size_t(i)]).bind_blob(3, rel.data(), rel.size());
        while (q.step()) std::printf("      %s %s %s %s gen %lld mtime %lld codec '%s'\n", q.text(0).c_str(), q.text(1) == l.ids->root_id(l.roots[0]) ? "one" : "two",
                                     q.blob(2).c_str(), q.text(3).c_str(), (long long)q.i64(4), (long long)q.i64(5), q.text(6).c_str());
    }
    std::printf("   %d moves during 12 scans: %d of %d ids where their song is, %d rows online\n", moves, same, n, l.online());
    CHECK(moves > 50 && same == n && l.online() == n);
}

static void test_weak_content(const std::string& tmp) {
    Lib l(tmp + "/silent");   // silence of one length: no evidence in the audio, so time stamp, size and tags must agree
    song(l.at("s.wav"), {0, "", "", 3000, true});
    l.scan();
    std::string s = l.id("s.wav"), p = l.playlist({s});
    mv(l.at("s.wav"), l.at("moved.wav"));
    l.scan();
    CHECK(l.id("moved.wav") == s);
    rm(l.at("moved.wav"));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    song(l.at("other.wav"), {0, "", "", 3000, true});
    l.scan();
    CHECK(!l.id("other.wav").empty() && l.id("other.wav") != s && l.status(s) == "missing" && l.entries(p) == (Ids_{s}));
    // The same tags on another recording are not the same song.
    song(l.at("one.wav"), {1, "Same", "Tags"});
    l.scan();
    std::string one = l.id("one.wav");
    rm(l.at("one.wav"));
    song(l.at("two.wav"), {2, "Same", "Tags"});
    l.scan();
    CHECK(l.id("two.wav") != one && l.status(one) == "missing");
    // A damaged file keeps its id; gone and back it is read again.
    song(l.at("d.wav"), {7, "Damaged", "D"});
    l.scan();
    std::string d = l.id("d.wav"), pd = l.playlist({d});
    std::ofstream(l.at("d.wav"), std::ios::binary) << "not a sound file at all";
    l.scan();
    CHECK(l.status(d) == "corrupt" && l.entries(pd) == (Ids_{d}));
    mv(l.at("d.wav"), l.dir + "/d");
    l.scan();
    CHECK(l.status(d) == "missing" && l.title(d) == "Damaged");
    mv(l.dir + "/d", l.at("d.wav"));
    l.scan();
    CHECK(l.status(d) == "corrupt");
    song(l.at("d.wav"), {7, "Damaged", "D"});
    l.scan();
    CHECK(l.id("d.wav") == d && l.entries(pd) == (Ids_{d}));
}

// Two recordings of one length that are silent where the first samples of the fingerprint lie (C-SCANFIX part 1): the
// silence of an MP3 is no proof, so neither gets the id of the other. Place k of 16 starts at about frame 245 k, 78 long.
static void test_silent_start(const std::string& tmp) {
    const int n = 4000;
    for (bool while_away : {false, true}) {   // the other one is there already, or comes when the first has gone
        Lib l(tmp + "/quiet");
        song(l.at("keep.wav"), {1, "Keep", "K"});
        mp3_cbr(l.at("a.mp3"), 1, n, 0, 950, 1090);
        if (!while_away) mp3_cbr(l.at("b.mp3"), 2, n, 0, 950, 1090);
        l.scan();
        std::string a = l.id("a.mp3"), b = l.id("b.mp3"), p = l.playlist({a});
        CHECK(!a.empty() && a != b && b.empty() == while_away);
        rm(l.at("a.mp3"));
        if (while_away) mp3_cbr(l.at("b.mp3"), 2, n, 0, 950, 1090);
        else mv(l.at("b.mp3"), l.at("c.mp3"));
        l.scan();
        const char* now = while_away ? "b.mp3" : "c.mp3";
        CHECK(l.status(a) == "missing" && l.entries(p) == (Ids_{a}));
        CHECK(!l.id(now).empty() && l.id(now) != a && (while_away || l.id(now) == b));
    }
    Lib l(tmp + "/quiet");
    song(l.at("keep.wav"), {1, "Keep", "K"});
    mp3_cbr(l.at("a.mp3"), 1, n, 0, 3600, n);                                      // sound only at the end: that is enough
    l.scan();
    std::string a = l.id("a.mp3"), p = l.playlist({a});
    CHECK(l.q("SELECT length(content_fp) FROM tracks WHERE track_id=?1", a) == "64");
    mv(l.at("a.mp3"), l.at("sub/other name.mp3"));
    ::utimensat(AT_FDCWD, l.at("sub/other name.mp3").c_str(), nullptr, 0);
    l.scan();
    CHECK(!a.empty() && l.id("sub/other name.mp3") == a && l.entries(p) == (Ids_{a}));
    mp3_cbr(l.at("all.mp3"), 1, n, 0, n, n);                                       // nothing but silence: the time stamp decides
    l.scan();
    std::string s = l.id("all.mp3"), ps = l.playlist({s});
    CHECK(!s.empty() && l.q("SELECT content_fp FROM tracks WHERE track_id=?1", s) == "-");
    mv(l.at("all.mp3"), l.at("sub/all.mp3"));
    l.scan();
    CHECK(l.id("sub/all.mp3") == s);
    rm(l.at("sub/all.mp3"));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    mp3_cbr(l.at("all 2.mp3"), 1, n, 0, n, n);
    l.scan();
    CHECK(!l.id("all 2.mp3").empty() && l.id("all 2.mp3") != s && l.status(s) == "missing" && l.entries(ps) == (Ids_{s}));
}

// A library with fingerprints of the first kind (builds of the integration line): they are read again, once.
static void test_old_fingerprints(const std::string& tmp) {
    Lib l(tmp + "/fp1", {"music", "usb"});
    song(l.at("a.wav"), {1, "Alpha", "One"}); song(l.at("b.wav"), {2, "Beta", "One"}); song(l.at("u.wav", 1), {3, "Usb", "One"});
    l.scan();
    std::string a = l.id("a.wav"), b = l.id("b.wav"), u = l.id("u.wav", 1), p = l.playlist({a, b, u});
    CHECK(l.q("SELECT v FROM schema_meta WHERE k='fp_version'") == "2");
    std::string old(64, 'x');
    l.db->exec(("UPDATE tracks SET content_fp='" + old + "'").c_str());
    l.db->exec("DELETE FROM schema_meta WHERE k='fp_version'");
    mv(l.roots[1], l.dir + "/away");
    l.close(); l.open();
    CHECK(l.rep.outcome == "ok" && l.q("SELECT v FROM schema_meta WHERE k='fp_version'") == "2");
    CHECK(l.q("SELECT count(*) FROM tracks WHERE content_fp=''") == "3" && l.q("SELECT v FROM schema_meta WHERE k='schema_version'") == "2");
    l.scan();
    CHECK(l.id("a.wav") == a && l.q("SELECT length(content_fp) FROM tracks WHERE track_id=?1", a) == "64" && l.q("SELECT content_fp FROM tracks WHERE track_id=?1", a) != old);
    mv(l.at("a.wav"), l.at("sub/new.wav"));
    song(l.at("sub/new.wav"), {1, "Alpha, new tags", "One"});
    l.scan();
    CHECK(l.id("sub/new.wav") == a && l.id("b.wav") == b);
    std::string fp = l.q("SELECT content_fp FROM tracks WHERE track_id=?1", a);
    l.close(); l.open();                                                           // only once
    CHECK(!fp.empty() && l.q("SELECT content_fp FROM tracks WHERE track_id=?1", a) == fp);
    mv(l.dir + "/away", l.roots[1]);
    l.scan();
    CHECK(l.id("u.wav", 1) == u && l.entries(p) == (Ids_{a, b, u}) && l.q("SELECT count(*) FROM tracks WHERE length(content_fp)=64") == "3");
}

// A pass that is stopped at any point loses nothing, and the next one finishes the work.
static void test_cancel(const std::string& tmp) {
    Lib l(tmp + "/cancel");
    const int n = 600;
    for (int i = 0; i < n; ++i) song(l.at("in/" + std::to_string(i) + ".wav"), {i, "T" + std::to_string(i), "A", 500});
    l.scan();
    Ids_ want;
    for (int i = 0; i < n; ++i) want.push_back(l.id("in/" + std::to_string(i) + ".wav"));
    std::string p = l.playlist(want);
    for (int i = 0; i < n; ++i) mv(l.at("in/" + std::to_string(i) + ".wav"), l.at("out/" + std::to_string(i % 7) + "/" + std::to_string(i) + ".wav"));
    int stopped = 0;
    for (int after : {1, 150, 250, 420}) {
        int64_t before = l.scanner->progress().started_ms;
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        std::thread t([&] { l.scan(); });
        auto there = [&] { auto q = l.scanner->progress(); return q.started_ms != before && q.files_seen >= after; };
        for (int i = 0; i < 20000 && !there(); ++i) std::this_thread::sleep_for(std::chrono::microseconds(200));
        l.scanner->set_paused(true);
        t.join();
        if (l.scanner->progress().files_seen < n) ++stopped;
        l.scanner->set_paused(false);
        CHECK(l.entries(p) == want);
        int gone = 0;
        for (auto& id : want) if (l.status(id) != "online") ++gone;
        CHECK(gone == 0);
    }
    CHECK(stopped >= 2);
    l.scan();
    int same = 0;
    for (int i = 0; i < n; ++i) same += l.id("out/" + std::to_string(i % 7) + "/" + std::to_string(i) + ".wav") == want[size_t(i)];
    CHECK(same == n && l.online() == n && l.entries(p) == want);
}

// A database of 0.1.x (schema 1) knows nothing about the content of its files.
static void test_old_database(const std::string& tmp) {
    Lib l(tmp + "/old", {"music", "usb"});
    song(l.at("a.wav"), {1, "Alpha", "One"});
    song(l.at("b.wav"), {2, "", ""});
    song(l.at("c.wav"), {3, "Gamma", "One"});
    song(l.at("u.wav", 1), {4, "Usb", "One"});
    song(l.at("w.wav", 1), {5, "Usb 2", "One"});
    l.scan();
    std::string a = l.id("a.wav"), b = l.id("b.wav"), c = l.id("c.wav"), u = l.id("u.wav", 1), w = l.id("w.wav", 1);
    std::string p = l.playlist({a, b, c, u, w});
    for (const char* sql : {"DROP INDEX tracks_fp", "DROP INDEX tracks_nofp", "DROP INDEX playlist_items_track", "ALTER TABLE tracks DROP COLUMN content_fp",
                            "ALTER TABLE tracks DROP COLUMN missing_since", "UPDATE schema_meta SET v='1' WHERE k='schema_version'"}) l.db->exec(sql);
    l.close();
    mv(l.at("a.wav"), l.at("moved/a.wav"));                                        // moved while the Core was updated
    mv(l.at("b.wav"), l.at("moved/renamed.wav"));
    mv(l.roots[1], l.dir + "/away");                                               // and a drive not plugged in
    l.open();
    CHECK(l.rep.outcome == "migrated" && l.entries(p) == (Ids_{a, b, c, u, w}) && l.title(c) == "Gamma");
    l.scan();
    CHECK(l.id("moved/a.wav") == a && l.id("moved/renamed.wav") == b && l.id("c.wav") == c && l.status(u) == "offline");
    CHECK(l.entries(p) == (Ids_{a, b, c, u, w}));
    mv(l.dir + "/away", l.roots[1]);
    l.scan();
    CHECK(l.id("u.wav", 1) == u && l.id("w.wav", 1) == w);
    song(l.at("c2.wav"), {3, "Gamma new tags", "One"});                            // now the content of every file is known
    rm(l.at("c.wav"));
    song(l.at("u2.wav", 1), {4, "Usb new tags", "One"});
    rm(l.at("u.wav", 1));
    l.scan();
    CHECK(l.id("c2.wav") == c && l.id("u2.wav", 1) == u && l.entries(p) == (Ids_{a, b, c, u, w}));
    int backups = 0;
    for (auto& e : fs::directory_iterator(l.dir + "/backups")) { (void)e; ++backups; }
    CHECK(backups == 1);
}

// One write of a scan fails (disk full), or one statement stops half way (read error): the songs that are there are not
// called missing because of it, no id goes to another song, and the next scan puts everything right.
static int g_left;   // the fault comes when this reaches 0, once
static void test_write_fails(const std::string& t) {
    int faults = 0;
    for (bool commit : {true, false})
        for (int k = 1, quiet = 0; k < 400 && quiet < 2; ++k) {
            Lib l(t + "/write fails");
            song(l.at("a.wav"), {1, "Alpha", "One"}); song(l.at("b.wav"), {2, "Beta", "One"}); song(l.at("c.wav"), {3, "Gamma", "One"}); song(l.at("d.wav"), {4, "Delta", "One"});
            l.scan();
            std::string a = l.id("a.wav"), b = l.id("b.wav"), c = l.id("c.wav"), d = l.id("d.wav"), p = l.playlist({a, b, c, d});
            mv(l.at("a.wav"), l.at("moved/a.wav"));
            song(l.at("b.wav"), {2, "Beta, new tags", "One"});
            mv(l.at("d.wav"), l.at("moved/d.wav"));
            song(l.at("d.wav"), {5, "Epsilon", "Two"});
            g_left = k;
            sqlite3* h = l.db->raw();
            if (commit) sqlite3_commit_hook(h, [](void*) { return int(--g_left == 0); }, nullptr);
            else sqlite3_progress_handler(h, 40, [](void*) { return int(--g_left == 0); }, nullptr);
            l.scan();
            sqlite3_commit_hook(h, nullptr, nullptr);
            sqlite3_progress_handler(h, 0, nullptr, nullptr);
            if (g_left > 0) ++quiet; else ++faults;
            bool ok = l.status(c) == "online" && l.entries(p) == (Ids_{a, b, c, d}) && l.title(a) == "Alpha" && l.title(c) == "Gamma" && l.title(d) == "Delta" && sqlite3_get_autocommit(h) != 0;
            CHECK(ok);
            if (!ok) std::printf("  %s %d, after it: %s, %s, %s, %s; the last is now %s\n", commit ? "commit" : "stop", k, l.status(a).c_str(), l.status(b).c_str(), l.status(c).c_str(), l.status(d).c_str(), l.title(d).c_str());
            l.scan();
            ok = l.id("moved/a.wav") == a && l.id("b.wav") == b && l.id("c.wav") == c && l.id("moved/d.wav") == d && l.id("d.wav") != d && l.entries(p) == (Ids_{a, b, c, d}) &&
                 l.title(b) == "Beta, new tags" && l.title(d) == "Delta";
            CHECK(ok);
            if (!ok) std::printf("  %s %d, after the next scan: %s, %s, %s, %s\n", commit ? "commit" : "stop", k, l.status(a).c_str(), l.status(b).c_str(), l.status(c).c_str(), l.status(d).c_str());
        }
    CHECK(faults > 20);
}

// ---- one failed read is not a damaged file (C-SCANFIX part 2) ----
#ifdef FIDENNE_TEST_HOOKS
static std::string g_fault;       // the file that tells the worker what goes wrong (src/worker/main.cpp)
static void fault(const std::string& kind, const std::string& part) { std::ofstream(g_fault) << kind << " " << part << "\n"; }
static void no_fault() { ::unlink(g_fault.c_str()); }
#endif
static void stamp(const std::string& p, int t) {   // a time stamp that no other file has
    timespec ts[2] = {{t, 0}, {t, 0}};
    CHECK(::utimensat(AT_FDCWD, p.c_str(), ts, 0) == 0);
}

// A cleared fp1 is not evidence for whatever took the file's place while the Core was stopped.
static void test_first_scan(const std::string& t) {
    for (const std::string change : {"replace", "swap", "same stamp", "same tags", "swap after read error", "swap untagged"}) {
#ifndef FIDENNE_TEST_HOOKS
        if (change == "swap after read error") { std::printf("   left out: a build without FIDENNE_TEST_HOOKS\n"); continue; }
#endif
        Lib l(t + "/first");
        const bool untagged = change == "swap untagged";   // a displaced row still needs the old name for comparison
        song(l.at("a.wav"), {1, untagged ? "" : "Alpha", "One"});
        song(l.at("b.wav"), {2, untagged ? "" : "Bravo", "Two"});
        stamp(l.at("a.wav"), 1000);
        stamp(l.at("b.wav"), 2000);
        l.scan();
        std::string a = l.id("a.wav"), b = l.id("b.wav"), p = l.playlist({a, b});
        CHECK(!a.empty() && !b.empty() && a != b);
        CHECK(l.db->exec(("UPDATE tracks SET content_fp='" + std::string(64, 'x') + "'").c_str()));
        CHECK(l.db->exec("DELETE FROM schema_meta WHERE k='fp_version'"));
        l.close();
        const bool swap = change == "swap" || change == "swap after read error" || untagged;
        if (swap) {
            mv(l.at("a.wav"), l.at("tmp"));
            mv(l.at("b.wav"), l.at("a.wav"));
            mv(l.at("tmp"), l.at("b.wav"));
        } else {
            song(l.at("a.wav"), {12, change == "same tags" ? "Alpha" : "Other", "One"});
            stamp(l.at("a.wav"), change == "same stamp" ? 1000 : 3000);
        }
        l.open();
        CHECK(l.q("SELECT count(*) FROM tracks WHERE content_fp=''") == "2");
#ifdef FIDENNE_TEST_HOOKS
        if (change == "swap after read error") {
            fault("read_audio", "a.wav");
            l.scan();
            no_fault();
            CHECK(l.entries(p) == (Ids_{a, b}) && l.title(a) == "Alpha" && l.title(b) == "Bravo");
        }
#endif
        for (int pass = 0; pass < 2; ++pass) {
            l.scan();
            CHECK(l.entries(p) == (Ids_{a, b}) && l.title(a) == (untagged ? "b" : "Alpha") && l.title(b) == (untagged ? "a" : "Bravo"));
            if (swap) CHECK(l.id("b.wav") == a && l.id("a.wav") == b);
            else CHECK(!l.id("a.wav").empty() && l.id("a.wav") != a && l.status(a) == "missing" && l.id("b.wav") == b);
        }
    }
}

// The same duration is not enough for silence or periodic audio, even at the same path.
static void test_weak_replacement(const std::string& t) {
    for (const std::string change : {"silence", "square wave", "same stamp", "same tags"}) {
        Lib l(t + "/weak");
        auto write = [&](int half, const std::string& title, int time) {
            song(l.at("a.wav"), {0, title, "One", 44100, true});
            if (change == "square wave") {
                std::fstream f(l.at("a.wav"), std::ios::in | std::ios::out | std::ios::binary);
                f.seekp(-44100 * 4, std::ios::end);
                for (int i = 0; i < 44100; ++i) f.write((i / half) % 2 ? "\0\x10\0\x10" : "\0\xf0\0\xf0", 4);
            }
            stamp(l.at("a.wav"), time);
        };
        write(50, "Alpha", 1000);
        l.scan();
        std::string a = l.id("a.wav"), p = l.playlist({a});
        CHECK(!a.empty() && l.q("SELECT content_fp FROM tracks WHERE track_id=?1", a) == "-");
        l.scan();
        CHECK(l.id("a.wav") == a);
        write(25, change == "same tags" ? "Alpha" : "Other", change == "same stamp" ? 1000 : 2000);
        l.scan();
        std::string b = l.id("a.wav");
        CHECK(!b.empty() && b != a && l.status(a) == "missing" && l.entries(p) == (Ids_{a}));
        l.scan();
        CHECK(l.id("a.wav") == b && l.status(a) == "missing" && l.entries(p) == (Ids_{a}));
    }
}

static void test_bad_read(const std::string& t) {
#ifdef FIDENNE_TEST_HOOKS
    for (const std::string kind : {"crash_once", "crash", "read", "read_audio", "no worker"}) {
        Lib l(t + "/bad read", {"one", "two"});
        for (int i = 0; i < 6; ++i) song(l.at(std::to_string(i) + ".wav"), {i, "S" + std::to_string(i), "One"});
        song(l.at("keep.wav", 1), {20, "Keep", "One"});
        l.scan();
        Ids_ s;
        for (int i = 0; i < 6; ++i) s.push_back(l.id(std::to_string(i) + ".wav"));
        std::string p = l.playlist(s);
        mv(l.at("0.wav"), l.at("moved/0.wav"));
        mv(l.at("1.wav"), l.at("moved/1.wav", 1));
        song(l.at("2.wav"), {2, "New tags", "One"});
        mv(l.at("3.wav"), l.at("t")); mv(l.at("4.wav"), l.at("3.wav")); mv(l.at("t"), l.at("4.wav"));
        stamp(l.at("3.wav"), 1000); stamp(l.at("4.wav"), 2000);
        song(l.at("new.wav"), {21, "New", "One"});
        auto right = [&] {
            return l.id("moved/0.wav") == s[0] && l.id("moved/1.wav", 1) == s[1] && l.id("2.wav") == s[2] && l.title(s[2]) == "New tags" &&
                   l.id("4.wav") == s[3] && l.id("3.wav") == s[4] && l.id("5.wav") == s[5] && !l.id("new.wav").empty() && l.online() == 8 && l.entries(p) == s;
        };
        const std::string program = l.dir + "/worker";
        if (kind == "no worker") { cp(g_worker, program); ::chmod(program.c_str(), 0); l.replace_scanner(program); }
        else fault(kind, ".wav");
        for (int i = 0; i < (kind == "crash" ? 2 : 5); ++i) {
            l.scan();
            if (kind == "crash_once") { CHECK(right()); continue; }
            CHECK(l.entries(p) == s && l.id("5.wav") == s[5] && !l.id("keep.wav", 1).empty() && l.status(s[2]) == "online" && l.title(s[2]) == "S2");
            CHECK(l.id("new.wav").empty() && l.id("moved/0.wav").empty() && l.id("moved/1.wav", 1).empty());
            CHECK(l.q("SELECT count(*) FROM tracks WHERE status='corrupt' AND mtime_ns<>0") == "0");   // nothing is called damaged
        }
        no_fault();
        if (kind == "no worker") ::chmod(program.c_str(), 0755);
        l.scan();
        CHECK(right());
        if (!right()) std::printf("  %s\n", kind.c_str());
    }
    {   // a file that brings the worker down in three passes is damaged, until it changes
        Lib l(t + "/bad read");
        song(l.at("a.wav"), {1, "Alpha", "One"}); song(l.at("b.wav"), {2, "Beta", "One"});
        l.scan();
        std::string a = l.id("a.wav"), p = l.playlist({a});
        song(l.at("a.wav"), {1, "Alpha 2", "One"});
        fault("crash", "a.wav");
        auto probed = [&] { return l.scanner->status_json()["last"]["probed"].get<int64_t>(); };
        for (int i = 1; i <= 5; ++i) {
            l.scan();
            CHECK(l.status(a) == (i < 3 ? "online" : "corrupt") && l.entries(p) == (Ids_{a}) && probed() == (i <= 3 ? 1 : 0));
        }
        CHECK(l.q("SELECT mtime_ns<>0 FROM tracks WHERE track_id=?1", a) == "1");
        no_fault();
        ::utimensat(AT_FDCWD, l.at("a.wav").c_str(), nullptr, 0);
        l.scan();
        CHECK(l.id("a.wav") == a && l.title(a) == "Alpha 2" && l.online() == 2);
        song(l.at("a.wav"), {1, "Alpha 3", "One"});                                // the disk is no crash, however often
        fault("read", "a.wav");
        for (int i = 1; i <= 6; ++i) { l.scan(); CHECK(l.status(a) == "online" && l.title(a) == "Alpha 2"); }
        fault("crash", "a.wav");
        l.scan();
        CHECK(l.status(a) == "online");
        no_fault();
        l.scan();
        CHECK(l.id("a.wav") == a && l.title(a) == "Alpha 3");
    }
    {   // a fingerprint that cannot be read is not "none"
        Lib l(t + "/bad read");
        song(l.at("a.wav"), {1, "Alpha", "One"}); song(l.at("b.wav"), {2, "Beta", "One"});
        l.scan();
        std::string a = l.id("a.wav"), p = l.playlist({a});
        l.db->exec("UPDATE tracks SET content_fp=''");
        for (const char* kind : {"read_audio", "crash"}) {
            fault(kind, "a.wav");
            l.scan();
            CHECK(l.q("SELECT count(*) FROM tracks WHERE content_fp=''") == "1");
        }
        no_fault();
        l.scan();
        mv(l.at("a.wav"), l.at("c.wav")); stamp(l.at("c.wav"), 1000);
        l.scan();
        CHECK(l.id("c.wav") == a && l.entries(p) == (Ids_{a}));
    }
#else
    (void)t;
    std::printf("   left out: a build without FIDENNE_TEST_HOOKS\n");
#endif
}

// A song has moved and another file lies at its old place, which cannot be read (at first, for long, or it is damaged): the
// song at its new place is not a copy, so it never gets an id of its own.
static void test_old_place_unread(const std::string& t) {
#ifdef FIDENNE_TEST_HOOKS
    for (const std::string kind : {"read", "read_audio", "crash", "damaged", "closed"}) for (size_t from : {0, 1}) for (size_t to : {0, 1}) for (const char* name : {"0.wav", "z.wav", "sub/0.wav"}) for (int bad : {1, 2, 5}) {
        if (kind == "closed" && ::geteuid() == 0) continue;
        Lib l(t + "/old place", {"one", "two"});
        song(l.at("k.wav", 0), {90, "K0", "K"}); song(l.at("k.wav", 1), {91, "K1", "K"}); song(l.at("m.wav", from), {1, "Alpha", "One"});
        l.scan();
        std::string a = l.id("m.wav", from), p = l.playlist({a});
        mv(l.at("m.wav", from), l.at(name, to));
        song(l.at("m.wav", from), {2, "Other", "Two", 2300});
        if (kind == "damaged") std::ofstream(l.at("m.wav", from), std::ios::binary) << "not a sound file at all";
        else if (kind == "closed") ::chmod(l.at("m.wav", from).c_str(), 0);
        else fault(kind, "/m.wav");
        bool ok = true;
        for (int i = 0; i < bad; ++i) {
            l.scan();
            std::string now = l.id(name, to);
            ok = ok && (now.empty() || now == a) && l.entries(p) == (Ids_{a});
        }
        if (bad == 5) ok = ok && l.id(name, to) == a;                              // it does not wait for ever
        no_fault();
        ::chmod(l.at("m.wav", from).c_str(), 0644);
        if (kind == "damaged") song(l.at("m.wav", from), {2, "Other", "Two", 2300});
        ::utimensat(AT_FDCWD, l.at("m.wav", from).c_str(), nullptr, 0);
        l.scan(); l.scan();
        ok = ok && l.id(name, to) == a && !l.id("m.wav", from).empty() && l.online() == 4 && l.title(a) == "Alpha" && l.entries(p) == (Ids_{a});
        CHECK(ok);
        if (!ok) std::printf("  %s, from %zu to %zu %s, %d passes\n", kind.c_str(), from, to, name, bad);
    }
    // The walk could read them, the second look at the end could not: songs that change places.
    for (const char* part : {"/a.wav", "/b.wav", ".wav"}) for (bool two : {false, true}) {
        Lib l(t + "/second look", {"one", "two"});
        const size_t r = two ? 1 : 0;
        song(l.at("k.wav", 0), {90, "K0", "K"}); song(l.at("k.wav", 1), {91, "K1", "K"});
        song(l.at("a.wav"), {1, "Alpha", "One"}); song(l.at("b.wav", r), {2, "Beta", "Two", 2300});
        l.scan();
        std::string a = l.id("a.wav"), b = l.id("b.wav", r), p = l.playlist({a, b});
        mv(l.at("a.wav"), l.dir + "/t"); mv(l.at("b.wav", r), l.at("a.wav")); mv(l.dir + "/t", l.at("b.wav", r));
        l.close(); l.open();                                                       // a worker that was asked for nothing yet
        fault("read_again", part);
        l.scan(); l.scan();
        CHECK(l.entries(p) == (Ids_{a, b}));
        no_fault();
        l.scan();
        bool ok = l.id("b.wav", r) == a && l.id("a.wav") == b && l.title(a) == "Alpha" && l.title(b) == "Beta" && l.online() == 4;
        CHECK(ok);
        if (!ok) std::printf("  second look, %s, %d folders\n", part, two ? 2 : 1);
    }
#else
    (void)t;
#endif
}

// Two folders whose files change at the same time (review B-3 to B-5): a song keeps its id whichever folder is read first.
static void test_folders_at_once(const std::string& t) {
    for (size_t x : {0, 1}) {
        const size_t y = 1 - x;
        {   // two albums with the same file names change places
            Lib l(t + "/swap", {"one", "two"});
            std::vector<std::string> ids;
            for (int i = 0; i < 6; ++i) for (size_t r : {0, 1}) song(l.at("Disc/" + std::to_string(i) + ".wav", r), {i + 50 * int(r), "S" + std::to_string(i + 50 * int(r)), "A", uint32_t(2000 + i + 50 * int(r))});
            song(l.at("k.wav", 0), {90, "K0", "K"}); song(l.at("k.wav", 1), {91, "K1", "K"});
            l.scan();
            for (int i = 0; i < 6; ++i) for (size_t r : {0, 1}) ids.push_back(l.id("Disc/" + std::to_string(i) + ".wav", r));
            std::string p = l.playlist(ids);
            mv(l.at("Disc", x), l.dir + "/aside"); mv(l.at("Disc", y), l.at("Disc", x)); mv(l.dir + "/aside", l.at("Disc", y));
            l.scan();
            int kept = 0;
            for (int i = 0; i < 6; ++i) for (size_t r : {0, 1}) kept += l.id("Disc/" + std::to_string(i) + ".wav", 1 - r) == ids[size_t(i) * 2 + r];
            CHECK(kept == 12 && l.online() == 14 && l.entries(p) == ids);
        }
        {   // a folder is taken out, a song in it is copied (into it, into the other one), and it is added again
            Lib l(t + "/again", {"one", "two"});
            song(l.at("k.wav", x), {90, "K0", "K"}); song(l.at("k.wav", y), {91, "K1", "K"}); song(l.at("m/song.wav", x), {1, "One", "A"});
            l.scan();
            std::string a = l.id("m/song.wav", x), p = l.playlist({a});
            CHECK(l.scanner->remove_root(l.roots[x]) == 2);
            for (auto n : {"a copy.wav", "z/copy.wav"}) cp(l.at("m/song.wav", x), l.at(n, x));
            cp(l.at("m/song.wav", x), l.at("copy.wav", y));
            CHECK(l.scanner->add_root(l.roots[x]));
            l.scan();
            CHECK(l.id("m/song.wav", x) == a && l.online() == 6 && l.entries(p) == (Ids_{a}));
        }
        {   // a deleted file is put back to its place, and a copy of it replaces a song in the other folder
            Lib l(t + "/restored", {"one", "two"});
            song(l.at("k.wav", x), {90, "K0", "K"}); song(l.at("k.wav", y), {91, "K1", "K"});
            song(l.at("s.wav", x), {1, "One", "A"}); song(l.at("o.wav", y), {2, "Other", "B", 2300});
            l.scan();
            std::string a = l.id("s.wav", x), p = l.playlist({a});
            mv(l.at("s.wav", x), l.dir + "/bin.wav");
            l.scan();
            CHECK(l.status(a) == "missing");
            mv(l.dir + "/bin.wav", l.at("s.wav", x));
            cp(l.at("s.wav", x), l.at("o.wav", y));
            l.scan();
            CHECK(l.id("s.wav", x) == a && l.online() == 4 && l.entries(p) == (Ids_{a}));
        }
        {   // a drive is back, and a song has left it for the other folder before the first scan
            Lib l(t + "/drive", {"one", "two"});
            song(l.at("k.wav", x), {90, "K0", "K"}); song(l.at("k.wav", y), {91, "K1", "K"}); song(l.at("s.wav", x), {1, "One", "A"});
            l.scan();
            std::string a = l.id("s.wav", x), p = l.playlist({a});
            mv(l.roots[x], l.dir + "/off");
            l.scanner->set_retry_ms(0, 0);
            l.scan(); l.scan();
            CHECK(l.status(a) == "offline");
            cp(l.dir + "/off/s.wav", l.at("copy.wav", y));                         // a copy does not wait any more: the drive is away for long
            l.scan();
            CHECK(!l.id("copy.wav", y).empty() && l.id("copy.wav", y) != a && l.status(a) == "offline");
            rm(l.at("copy.wav", y));
            l.scan();
            mv(l.dir + "/off", l.roots[x]);
            mv(l.at("s.wav", x), l.at("s.wav", y));
            l.scan();
            CHECK(l.id("s.wav", y) == a && l.online() == 3 && l.entries(p) == (Ids_{a}));
        }
    }
}

// ---- faults in the library and in the folders (core-dbkeep) ----
static int64_t g_at;              // a fault comes when this reaches 0, once
static Scanner* g_index_of;       // only count while this scanner is in its last phase, "index"
enum class Fault { Commit, Stop, StopInIndex, Refuse, RefuseInIndex };   // Refuse: one statement cannot even be prepared, the transaction stays open
static void arm(Lib& l, Fault f, int64_t at) {
    g_at = at;
    g_index_of = f == Fault::StopInIndex || f == Fault::RefuseInIndex ? l.scanner.get() : nullptr;
    sqlite3* h = l.db->raw();
    if (f == Fault::Commit) sqlite3_commit_hook(h, [](void*) { return int(--g_at == 0); }, nullptr);
    else if (f == Fault::Refuse || f == Fault::RefuseInIndex)
        sqlite3_set_authorizer(h, [](void*, int what, const char*, const char*, const char*, const char*) {
            return (what == SQLITE_UPDATE || what == SQLITE_INSERT || what == SQLITE_SELECT) && (!g_index_of || g_index_of->progress().phase == "index") && --g_at == 0 ? SQLITE_DENY : SQLITE_OK; }, nullptr);
    else sqlite3_progress_handler(h, f == Fault::Stop ? 40 : 1, [](void*) { return int((!g_index_of || g_index_of->progress().phase == "index") && --g_at == 0); }, nullptr);
}
static bool disarm(Lib& l) {      // did it come?
    sqlite3_commit_hook(l.db->raw(), nullptr, nullptr);
    sqlite3_progress_handler(l.db->raw(), 0, nullptr, nullptr);
    sqlite3_set_authorizer(l.db->raw(), nullptr, nullptr);
    return g_at <= 0;
}

// A song goes to another folder and its old place is filled again, while one statement of the scan fails: the walk of the
// first folder ends early, so nobody may say yet that the song at its new place is a new one.
static void test_fault_two_folders(const std::string& t) {
    int faults = 0, lost = 0;
    for (size_t from : {0, 1}) for (bool same_title : {false, true}) for (Fault f : {Fault::Commit, Fault::Stop}) {
        // The new file has the old one's title: it may as well be a better copy of the same song, and keep the id where it is.
        // Which of the two depends on the folder that is read first; a fault must not change it.
        bool stays = false;
        for (int k = 0, quiet = 0; k < 900 && quiet < 2; ++k) {
            Lib l(t + "/fault two", {"one", "two"});
            const size_t to = 1 - from;
            song(l.at("01.wav", from), {1, "Alpha", "One"}); song(l.at("02.wav", from), {2, "Beta", "One"}); song(l.at("z.wav", to), {3, "Gamma", "One"});
            l.scan();
            std::string a = l.id("01.wav", from), b = l.id("02.wav", from), c = l.id("z.wav", to), p = l.playlist({a, b, c});
            mv(l.at("01.wav", from), l.at("moved/01.wav", to));
            song(l.at("01.wav", from), {7, same_title ? "Alpha" : "Eta", same_title ? "One" : "Two"});
            if (k) arm(l, f, k);
            l.scan();
            if (k && !disarm(l)) { ++quiet; continue; }
            faults += k > 0;
            l.scan(); l.scan();
            if (k == 0) stays = same_title && l.id("01.wav", from) == a;
            bool ok = (stays ? l.id("01.wav", from) : l.id("moved/01.wav", to)) == a && l.status(a) == "online" && l.online() == 4 && l.entries(p) == (Ids_{a, b, c});
            if (!ok && !lost++) std::printf("  first: from %zu, %s %d%s\n", from, f == Fault::Commit ? "commit" : "stop", k, same_title ? ", same title" : "");
        }
    }
    std::printf("   %d faults, %d cost a song its id\n", faults, lost);
    CHECK(faults > 200 && lost == 0);
}

// What one flush writes is saved whole or not at all, and a file that waits for the end of the walk is given its row in one
// piece: a list of places half old and half new would send an id to another song.
// The song that comes back lies above the others: the folder it is in is read first, so there is one flush. Next to them it
// would come somewhere in the middle, as the file system lists them, and what was read before it is saved in a flush of its own.
static void test_all_or_none(const std::string& t) {
    int faults = 0;
    for (Fault f : {Fault::Stop, Fault::Refuse}) for (int k = 1, quiet = 0; k < 4000 && quiet < 3; k += 1 + k / 40) {
        Lib l(t + "/all or none");
        for (int i = 0; i < 6; ++i) song(l.at("in/" + std::to_string(i) + ".wav"), {i, "Old", "One"});
        l.scan();
        std::string a = l.id("in/5.wav"), p = l.playlist({a});
        mv(l.at("in/5.wav"), l.dir + "/aside.wav");
        l.scan();
        mv(l.dir + "/aside.wav", l.at("back.wav"));
        for (int i = 0; i < 5; ++i) song(l.at("in/" + std::to_string(i) + ".wav"), {i, "New title", "One"});
        arm(l, f, k);
        if (f == Fault::Stop) sqlite3_progress_handler(l.db->raw(), 1, [](void*) { return int(--g_at == 0); }, nullptr);
        l.scan();
        if (!disarm(l)) { ++quiet; continue; }
        ++faults;
        int done = std::atoi(l.q("SELECT count(*) FROM tracks WHERE title='New title'").c_str()) + (l.id("back.wav") == a);
        CHECK(done == 0 || done == 6);
        if (done != 0 && done != 6) std::printf("  stopped at %d: %d of 6 saved\n", k, done);
        l.scan();
        CHECK(l.id("back.wav") == a && l.online() == 6 && l.entries(p) == (Ids_{a}));
    }
    int settled = 0;
    for (Fault f : {Fault::StopInIndex, Fault::RefuseInIndex}) for (int k = 1, quiet = 0; k < 20000 && quiet < 3; k += f == Fault::StopInIndex ? 5 : 1) {   // a -> b -> c, all three wait for the end of the walk
        Lib l(t + "/settle");
        for (const char* n : {"a", "b", "c"}) song(l.at(std::string(n) + ".wav"), {n[0], n, "One", uint32_t(2000 + n[0])});   // the size tells them apart, the time stamps may be equal
        l.scan();
        std::string a = l.id("a.wav"), b = l.id("b.wav"), c = l.id("c.wav"), p = l.playlist({a, b, c});
        mv(l.at("c.wav"), l.at("d.wav")); mv(l.at("b.wav"), l.at("c.wav")); mv(l.at("a.wav"), l.at("b.wav"));
        arm(l, f, k);
        l.scan();
        if (!disarm(l)) { ++quiet; continue; }
        ++settled;
        std::string wrong = l.q("SELECT count(*) FROM tracks WHERE status='online' AND (track_id=?1 AND title<>'a')", a);
        CHECK(wrong == "0" && sqlite3_get_autocommit(l.db->raw()) != 0);
        l.scan();
        bool ok = l.id("b.wav") == a && l.id("c.wav") == b && l.id("d.wav") == c && l.online() == 3 && l.title(a) == "a" && l.title(b) == "b" && l.title(c) == "c" && l.entries(p) == (Ids_{a, b, c});
        CHECK(ok);
        if (!ok) std::printf("  settle, stopped at %d\n", k);
    }
    std::printf("   %d faults in a flush, %d after the walk\n", faults, settled);
    CHECK(faults > 50 && settled > 50);
}

// A place that cannot be read just now is not an empty one.
static std::string g_deny;        // opendir() of a path with this in it fails with g_errno
static std::atomic<int> g_errno{0}, g_denied{0};
static std::atomic<int> g_slow_ms{0};   // opendir() of a path that ends in /one takes this long
static std::atomic<bool> g_bad_stat{false}, g_hang{false};   // lstat() of .../bad.wav fails; opendir() of .../music/sub hangs
static std::atomic<Scanner*> g_bad_in{nullptr};               // only while this one scans
#ifdef __linux__
extern "C" int lstat(const char* p, struct stat* s) noexcept {
    static auto real = reinterpret_cast<int (*)(const char*, struct stat*)>(::dlsym(RTLD_NEXT, "lstat"));
    if (g_bad_stat && std::strstr(p, "/bad.wav")) { Scanner* in = g_bad_in; if (!in || in->scanning()) { errno = EIO; return -1; } }
    return real(p, s);
}
extern "C" DIR* opendir(const char* p) {
    static auto real = reinterpret_cast<DIR* (*)(const char*)>(::dlsym(RTLD_NEXT, "opendir"));
    while (g_hang && std::strstr(p, "/music/sub")) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (int ms = g_slow_ms; ms > 0 && std::strlen(p) > 4 && std::strcmp(p + std::strlen(p) - 4, "/one") == 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    if (g_errno && std::strstr(p, g_deny.c_str())) { ++g_denied; errno = g_errno; return nullptr; }
    return real(p);
}
#endif
// A song has moved, and its old folder does not answer for some passes (C-SCANFIX part 3): the song waits for two of them.
static void test_folder_away(const std::string& t) {
#ifdef __linux__
    enum { Renamed = -1, Link = -2, Slow = -3 };
    for (int e : {EMFILE, ENOMEM, EHOSTUNREACH, ETIMEDOUT, EIO, EACCES, int(Renamed), int(Link), int(Slow)}) for (size_t x : {0, 1}) for (int bad : {1, 2, 3}) for (bool discarded : {false, true}) {
        if (e == Slow && (bad == 3 || discarded)) continue;
        const size_t y = 1 - x;                                                    // the folder "one" is walked first or last
        Lib l(t + "/away", x ? std::vector<std::string>{"two", "one"} : std::vector<std::string>{"one", "two"});
        l.replace_scanner(g_worker, 1);
        l.scanner->set_retry_ms(0, 0);
        song(l.at("a.wav", x), {1, "Alpha", "One"}); song(l.at("k.wav", x), {90, "K0", "K"}); song(l.at("k.wav", y), {91, "K1", "K"});
        l.scan();
        std::string a = l.id("a.wav", x), p = l.playlist({a});
        if (discarded) {   // there was a copy of it once: that is not the song that is missed
            cp(l.at("a.wav", x), l.at("copy.wav", y)); l.scan();
            CHECK(!l.id("copy.wav", y).empty());
            rm(l.at("copy.wav", y)); l.scan();
        }
        mv(l.at("a.wav", x), l.at("in/a.wav", y));
        song(l.at("new.wav", y), {3, "New", "One"});
        if (e > 0) { g_deny = "/one"; g_errno = e; }
        if (e == Slow) g_slow_ms = 1600;
        if (e == Renamed || e == Link) mv(l.roots[x], l.dir + "/elsewhere");
        if (e == Link) CHECK(::symlink((l.dir + "/elsewhere").c_str(), l.roots[x].c_str()) == 0);
        bool ok = true;
        for (int i = 1; i <= bad; ++i) {
            l.scan();
            std::string now = l.id("in/a.wav", y);
            ok = ok && l.entries(p) == (Ids_{a}) && (i <= 2 ? now.empty() : !now.empty() && now != a) && !l.id("new.wav", y).empty();
            if (e == Slow) std::this_thread::sleep_for(std::chrono::milliseconds(1000));   // the disk has woken up by now
        }
        g_errno = 0; g_slow_ms = 0;
        if (e == Link) ::unlink(l.roots[x].c_str());
        if (e == Renamed || e == Link) mv(l.dir + "/elsewhere", l.roots[x]);
        l.scan();
        ok = ok && l.entries(p) == (Ids_{a}) && l.online() == 4 && (l.id("in/a.wav", y) == a) == (bad <= 2) && l.status(a) == (bad <= 2 ? "online" : "missing");
        CHECK(ok);
        if (!ok) std::printf("  %s, one is folder %zu, %d passes%s\n", e > 0 ? std::strerror(e) : e == Renamed ? "renamed" : e == Link ? "a link" : "slow", x, bad, discarded ? ", with a discarded copy" : "");
    }
#else
    (void)t;
#endif
}

// While a file waits for a folder that is away, the row that was at its place must not stand for it: it is another song.
static void test_place_of_waiting(const std::string& t) {
    for (size_t x : {0, 1}) for (int old : {0, 1, 2}) for (int bad : {1, 2, 3}) for (bool same_title : {false, true}) {
        const size_t y = 1 - x;                                                    // folder x goes away
        Lib l(t + "/place of waiting", {"one", "two"});
        l.scanner->set_retry_ms(0, 0);
        song(l.at("k.wav", x), {90, "K0", "K"}); song(l.at("k.wav", y), {91, "K1", "K"});
        song(l.at("a.wav", y), {1, "Alpha", "One"}); song(l.at("b.wav", x), {2, same_title ? "Alpha" : "Beta", "One"});
        stamp(l.at("a.wav", y), 1000); stamp(l.at("b.wav", x), 2000);
        l.scan();
        const std::string a = l.id("a.wav", y), b = l.id("b.wav", x), p = l.playlist({a, b});
        mv(l.at("a.wav", y), old == 0 ? l.dir + "/kept" : old == 1 ? l.at("moved.wav", y) : l.at("b2.wav", x));   // out of the library, beside it, or into the other folder
        mv(l.at("b.wav", x), l.at("a.wav", y));
        mv(l.roots[x], l.dir + "/off");
        bool ok = true;
        for (int i = 1; i <= bad; ++i) {
            l.scan();
            const std::string now = l.id("a.wav", y);
            ok = ok && l.entries(p) == (Ids_{a, b}) && (old != 1 || l.id("moved.wav", y) == a);
            if (!same_title) ok = ok && now != a && now.empty() == (i <= 2) && l.status(a) == (old == 1 ? "online" : "missing");
        }
        mv(l.dir + "/off", l.roots[x]);
        l.scan();
        if (old == 0) { mv(l.dir + "/kept", l.at("back.wav", y)); l.scan(); }
        const std::string alpha = old == 0 ? l.id("back.wav", y) : old == 1 ? l.id("moved.wav", y) : l.id("b2.wav", x), beta = l.id("a.wav", y);
        ok = ok && l.entries(p) == (Ids_{a, b}) && !alpha.empty() && !beta.empty() && alpha != beta && l.online() == 4;
        if (!same_title) ok = ok && alpha == a && (bad <= 2 ? beta == b : beta != a && beta != b);
        CHECK(ok);
        if (!ok) std::printf("  folder %zu away for %d passes, old song %d, same title %d: %s %s\n", x, bad, old, same_title, alpha == a ? "alpha kept" : "alpha lost", beta == b ? "beta kept" : "beta lost");
    }
}

static void test_unreadable_place(const std::string& t) {
#ifdef __linux__
    for (int e : {EMFILE, ENOMEM, ECONNRESET, EHOSTUNREACH, EUCLEAN, EACCES, EIO, ESTALE}) {
        Lib l(t + "/errno", {"one", "two"});
        song(l.at("keep.wav"), {1, "Alpha", "One"}); song(l.at("sub/a.wav"), {2, "Beta", "One"}); song(l.at("sub/b.wav"), {3, "Gamma", "One"}); song(l.at("z.wav", 1), {4, "Zeta", "One"});
        l.scan();
        std::string a = l.id("sub/a.wav"), b = l.id("sub/b.wav"), p = l.playlist({a, b});
        cp(l.at("sub/a.wav"), l.at("copy.wav"));
        cp(l.at("sub/a.wav"), l.at("copy2.wav", 1));
        g_deny = "/one/sub"; g_errno = e; g_denied = 0;
        l.scan();
        CHECK(g_denied > 0 && l.status(a) != "missing" && l.status(b) != "missing");
        l.scan();                                                                  // it stays so: the copies do not wait for ever
        if (e != EIO && e != ESTALE) CHECK(!l.id("copy.wav").empty() && !l.id("copy2.wav", 1).empty());
        g_errno = 0;
        l.scan();
        bool ok = l.id("sub/a.wav") == a && l.id("sub/b.wav") == b && l.id("copy.wav") != a && l.id("copy2.wav", 1) != a && l.online() == 6 && l.entries(p) == (Ids_{a, b});
        CHECK(ok);
        if (!ok) std::printf("  %s\n", std::strerror(e));
        // A song leaves that folder for the other one and its place is filled again, while the folder cannot be read.
        mv(l.at("sub/b.wav"), l.at("b.wav", 1));
        song(l.at("sub/b.wav"), {9, "Theta", "Two"});
        g_errno = e;
        l.scan();
        g_errno = 0;
        l.scan();
        if (e != EACCES) CHECK(l.id("b.wav", 1) == b && l.status(b) == "online");
        CHECK(l.entries(p) == (Ids_{a, b}));
    }
    {   // very many of them
        Lib l(t + "/many");
        song(l.at("keep.wav"), {1, "Alpha", "One"});
        for (int i = 0; i < 1100; ++i) song(l.at("many/" + std::to_string(i) + "/a.wav"), {10 + i, "T", "One", 60});
        l.scan();
        CHECK(l.online() == 1101);
        g_deny = "/music/many/"; g_errno = EMFILE;
        l.scan();
        g_errno = 0;
        CHECK(l.online() == 1101);
    }
#endif
    if (::geteuid() == 0) return;
    Lib l(t + "/closed");   // the names can be listed, but nothing about the files can be asked
    song(l.at("keep.wav"), {1, "Alpha", "One"}); song(l.at("sub/a.wav"), {2, "Beta", "One"}); song(l.at("sub/deep/b.wav"), {3, "Gamma", "One"});
    l.scan();
    ::chmod(l.at("sub").c_str(), 0444);
    l.scan();
    CHECK(l.online() == 3);
    ::chmod(l.at("sub").c_str(), 0755);
}

// A pass that ended by an error is made again soon, also with the periodic pass off, and ever more rarely.
static void test_retry(const std::string& t) {
    auto passes = [](Lib& l) { return int(l.scanner->progress().passes_finished); };
    auto until = [](const std::function<bool()>& ok, int ms) { for (int i = 0; i < ms / 20 && !ok(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20)); return ok(); };
    {   // one failed commit in the first pass
        Lib l(t + "/retry");
        song(l.at("a.wav"), {1, "Alpha", "One"});
        l.scanner->set_retry_ms(200, 100000);
        arm(l, Fault::Commit, 2);
        l.scanner->start(true, 0, 1);
        CHECK(until([&] { return l.online() == 1; }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        CHECK(passes(l) == 2);                                                     // it went well: no third one
        l.scanner->stop();
        disarm(l);
    }
    {   // no commit works: at 0, 1, 5 s
        Lib l(t + "/retry");
        song(l.at("a.wav"), {1, "Alpha", "One"});
        l.scanner->set_retry_ms(1000, 100000);
        sqlite3_commit_hook(l.db->raw(), [](void*) { return 1; }, nullptr);
        l.scanner->start(true, 0, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(9000));
        CHECK(passes(l) >= 2 && passes(l) <= 3);
        CHECK(l.scanner->status_json()["last_scan_ms"] == 0);                      // nobody is told that the library is up to date
        l.scanner->stop();
        sqlite3_commit_hook(l.db->raw(), nullptr, nullptr);
    }
#ifdef __linux__
    {   // a folder with a read error on a disk that answers otherwise: not every time the disk is asked (each second here)
        Lib l(t + "/retry");
        song(l.at("a.wav"), {1, "Alpha", "One"}); song(l.at("sub/b.wav"), {2, "Beta", "One"});
        l.scan();
        const int before = passes(l);
        g_deny = "/music/sub"; g_errno = EIO;
        l.scanner->set_retry_ms(1000, 100000);
        l.scanner->start(true, 0, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(9000));
        CHECK(passes(l) - before >= 2 && passes(l) - before <= 3);
        g_errno = 0;
        CHECK(until([&] { return l.online() == 2; }, 3000));                       // the place is asked each second
        l.scanner->stop();
    }
    for (bool answers : {false, true}) {   // a file that fails for ever, the second time only while it is scanned: the place says yes then
        Lib l(t + "/retry");
        song(l.at("a.wav"), {1, "Alpha", "One"}); song(l.at("bad.wav"), {2, "Beta", "One"});
        l.scan();
        const int before = passes(l);
        g_bad_in = answers ? l.scanner.get() : nullptr;
        g_bad_stat = true;
        l.scanner->set_retry_ms(200, 100000);                                      // 15 x 200 ms between two passes that the place starts
        l.scanner->start(true, 0, 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(7500));
        const int n = passes(l) - before;
        CHECK(n >= 3 && n <= 5);
        if (n < 3 || n > 5) std::printf("  %d passes, answers %d\n", n, answers);
        g_bad_stat = false;
        CHECK(until([&] { return l.online() == 2; }, 5000));
        l.scanner->stop();
        g_bad_in = nullptr;
    }
    {   // the place hangs: one thread waits for it, no matter how often it is asked; then it is deleted while the folder is offline
        Lib l(t + "/retry");
        l.replace_scanner(g_worker, 1);
        song(l.at("a.wav"), {1, "Alpha", "One"}); song(l.at("sub/b.wav"), {2, "Beta", "One"});
        l.scan();
        const std::string b = l.id("sub/b.wav"), p = l.playlist({b});
        g_deny = "/music/sub"; g_errno = EIO;
        l.scanner->set_retry_ms(60000, 100000);                                    // not by the growing pause
        l.scanner->start(true, 0, 1);
        CHECK(until([&] { return l.status(b) == "offline"; }, 5000));
        g_hang = true;
        CHECK(until([&] { return l.scanner->blocked_probes() == 1; }, 5000));
        int most = 0;
        until([&] { most = std::max(most, l.scanner->blocked_probes()); return false; }, 4000);
        CHECK(most >= 1 && most <= 2);
        mv(l.at("sub"), l.dir + "/bin");
        g_errno = 0; g_hang = false;
        CHECK(until([&] { return l.online() == 1; }, 3500));
        CHECK(l.status(b) == "missing" && l.entries(p) == (Ids_{b}) && l.scanner->blocked_probes() == 0);
        l.scanner->stop();
    }
#endif
    {   // somebody else reads something that always fails: that is not the scan's error
        Lib l(t + "/retry");
        for (int i = 0; i < 300; ++i) song(l.at(std::to_string(i) + ".wav"), {i, "T" + std::to_string(i), "One", 300});
        std::atomic<bool> end{false};
        std::thread th([&] { while (!end) { { std::lock_guard<std::mutex> g(l.mu); Stmt s = l.db->prep("SELECT * FROM no_such_table"); s.step(); } std::this_thread::sleep_for(std::chrono::microseconds(500)); } });
        l.scan();
        end = true;
        th.join();
        CHECK(l.online() == 300);
    }
}

// A walk was ended early, and then things change: what it saw does not count as seen by the next one.
static void test_after_stopped_walk(const std::string& t) {
    Lib l(t + "/stopped");
    std::vector<std::string> ids;
    song(l.at("gone.wav"), {99, "Gone", "One"});
    auto name = [&](const char* d, int i) { return l.at(std::string(d) + std::to_string(i) + ".wav"); };
    for (int i = 0; i < 12; ++i) song(name("s", i), {i, "S" + std::to_string(i), "One", uint32_t(2000 + i)});
    l.scan();
    for (int i = 0; i < 12; ++i) ids.push_back(l.id("s" + std::to_string(i) + ".wav"));
    std::string gone = l.id("gone.wav"), p = l.playlist(ids);
    arm(l, Fault::Commit, 3);                                                      // the first batch is saved, the end of the walk is not
    l.scan();
    CHECK(disarm(l));
    rm(l.at("gone.wav"));
    for (int i = 0; i < 12; ++i) { mv(name("s", i), name("m", i)); song(name("s", i), {100 + i, "N" + std::to_string(i), "Two", uint32_t(2100 + i)}); }
    l.scan();
    int kept = 0;
    for (int i = 0; i < 12; ++i) kept += l.id("m" + std::to_string(i) + ".wav") == ids[size_t(i)];
    CHECK(kept == 12 && l.status(gone) == "missing" && l.online() == 24 && l.entries(p) == ids);
}

// The Core is stopped between two folders of the walk: what was not looked at is not gone.
static void test_core_stopped(const std::string& t) {
    Lib l(t + "/core stopped");
    for (int i = 0; i < 400; ++i) song(l.at(std::to_string(i % 40) + "/" + std::to_string(i / 40) + "/a.wav"), {i, "S" + std::to_string(i), "One", 60});
    l.scan();
    int gone = 0;
    for (int k = 0; k < 60; ++k) {
        l.close(); l.open();
        std::thread th([&] { l.scan(); });
        std::this_thread::sleep_for(std::chrono::microseconds(300 + 150 * k));
        l.scanner->stop();
        th.join();
        gone += l.q("SELECT count(*) FROM tracks WHERE status='missing'") != "0";
    }
    if (gone) std::printf("  %d of 60 stops called songs missing\n", gone);
    CHECK(gone == 0);
}

// A folder is taken out while the library cannot be written: it stays, with everything in it.
static void test_remove_fails(const std::string& t) {
    int refused = 0;
    for (int k = 0; k < 400; ++k) {
        Lib l(t + "/remove", {"one", "two", "three"});
        for (size_t i = 0; i < 3; ++i) song(l.at("a.wav", i), {int(i), "S" + std::to_string(i), "One"});
        l.scan();
        std::string b = l.id("a.wav", 1), p = l.playlist({b});
        auto roots = l.scanner->roots();
        if (k == 0) sqlite3_commit_hook(l.db->raw(), [](void*) { return 1; }, nullptr);
        else { g_at = k; sqlite3_progress_handler(l.db->raw(), 7, [](void*) { return int(--g_at == 0); }, nullptr); }
        int64_t n = l.scanner->remove_root(l.roots[1]);
        sqlite3_commit_hook(l.db->raw(), nullptr, nullptr);
        sqlite3_progress_handler(l.db->raw(), 0, nullptr, nullptr);
        if (n >= 0) {
            CHECK(n == 1 && l.online() == 2 && l.scanner->roots().size() == 2 && l.q("SELECT count(*) FROM library_roots") == "2");
            if (g_at > 0) break;                                                   // late enough for no fault
            continue;
        }
        ++refused;
        CHECK(n == -2 && l.scanner->roots() == roots && l.online() == 3 && l.id("a.wav", 1) == b && l.q("SELECT count(*) FROM library_roots") == "3");
        l.scan();
        CHECK(l.online() == 3 && l.scanner->remove_root(l.roots[1]) == 1 && l.online() == 2 && l.status(b) == "missing" && l.entries(p) == (Ids_{b}));
        l.scan();
        CHECK(l.online() == 2);
    }
    std::printf("   %d times refused\n", refused);
    CHECK(refused > 5);
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <fidenne-scan-worker>\n", argv[0]); return 2; }
    g_worker = argv[1];
    log::init("", false);
    const char* base = std::getenv("FIDENNE_TEST_TMP");
    std::string t = std::string(base && *base ? base : "/tmp") + "/fid-keep-XXXXXX";
    std::vector<char> b(t.begin(), t.end());
    b.push_back(0);
    if (!::mkdtemp(b.data())) return 2;
    std::string tmp = fs::canonical(b.data()).string();
#ifdef FIDENNE_TEST_HOOKS
    g_fault = tmp + "/worker-fault";
    ::setenv("FIDENNE_TEST_WORKER_FAULT", g_fault.c_str(), 1);
#endif
    struct { const char* name; void (*run)(const std::string&); } tests[] = {
        {"move and rename", test_move_and_rename}, {"missing", test_missing}, {"copies", test_copies}, {"thrown away copy", test_thrown_away_copy}, {"two folders", test_thrown_away_copy_two_roots}, {"crowd", test_crowd}, {"drive away", test_drive_away},
        {"another root", test_other_root}, {"same place", test_same_place}, {"readable later", test_unreadable_at_first},
        {"weak content", test_weak_content}, {"moving meanwhile", test_moving_while_scanning},
        {"silent start", test_silent_start}, {"old fingerprints", test_old_fingerprints},
        {"first scan", test_first_scan}, {"weak replacement", test_weak_replacement},
        {"cancelled scan", test_cancel}, {"old database", test_old_database},
        {"folders at once", test_folders_at_once}, {"a write fails", test_write_fails}, {"fault, 2 folders", test_fault_two_folders}, {"all or none", test_all_or_none},
        {"unreadable place", test_unreadable_place}, {"folder away", test_folder_away}, {"place of waiting", test_place_of_waiting}, {"stopped walk", test_after_stopped_walk}, {"Core stopped", test_core_stopped}, {"one bad read", test_bad_read}, {"old place unread", test_old_place_unread}, {"retry", test_retry}, {"remove fails", test_remove_fails}};
    for (auto& x : tests) {
        if (argc > 2 && std::string(argv[2]) != x.name) continue;
        int f = g_fail, k = g_pass;
        x.run(tmp);
        std::printf("%-16s %d passed, %d failed\n", x.name, g_pass - k, g_fail - f);
    }
    rm(tmp);
    std::printf("playlist keep tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
