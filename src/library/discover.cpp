// SPDX-License-Identifier: GPL-3.0-only
#include "discover.hpp"
#include "probe.hpp"
#include "root_store.hpp"
#include "../common/util.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include "platform/files.hpp"
#include "platform/fspath.hpp"
#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fidenne {

namespace {

std::string ascii_lower(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}

bool is_ascii(const std::string& s) {
    for (unsigned char c : s) if (c >= 0x80) return false;
    return true;
}

std::string normalise_name(const std::string& name) {
    if (is_ascii(name)) return ascii_lower(name);
    auto n = utf8_nfc(name);   // macOS hands out NFD Hangul
    return ascii_lower(n ? *n : name);
}

const char* const kExactNames[] = {
    "music", "musics", "my music", "mymusic", "audio", "audios", "flac", "lossless", "hi-res", "hires",
    "hi-fi", "hifi", "songs", "mp3", "sound", "음악", "뮤직", "노래", "ミュージック", "音楽", "音乐"};
const char* const kWords[] = {
    "music", "audio", "flac", "lossless", "hi-res", "hires", "hifi", "hi-fi", "음악", "뮤직", "ミュージック", "音楽", "音乐"};

// Names no album has (inside a root these are skipped).
const char* const kSystemDirs[] = {
    "@eadir", "#recycle", "#snapshot", "@recycle", "@recently-snapshot", "@sharesnap", "@appstore",
    "@database", "@logfiles", "@quarantine", "$recycle.bin", "system volume information"};
// Skipped only while looking for music folders: harmless there, but a real album can carry these names.
const char* const kDiscoveryOnlySkip[] = {"lost+found", "network trash folder", "temporary items", "backups.backupdb"};

std::atomic<int> g_abandoned{0};

constexpr int kExactPts = 6, kWordPts = 3, kAudioPts = 4, kMostlyAudioPts = 2, kStrongPts = 6;
constexpr size_t kMaxEntriesPerDir = 20000;
constexpr size_t kMaxNamedChildren = 64;
constexpr int kEvidenceDirsPerCandidate = 40;
constexpr size_t kMaxUnreadable = 64;

struct Node {
    std::string path, name;
    int depth = 0;
    int parent = -1;
    int name_match = 0;
    bool direct = false;
    bool opened = false, readable = true, partial = false;
    int open_errno = 0;
    int64_t audio = 0, other = 0;
    int cand_anc = -1;   // nearest named ancestor (or self) within candidate depth
};

struct State {
    std::mutex m;
    std::condition_variable cv;
    bool done = false, abandon = false;
    std::vector<Node> nodes;
    int64_t dirs = 0;
    std::string trunc;
};

struct DirRead {
    bool ok = false;
    int err = 0;
    int64_t audio = 0, other = 0;
    bool partial = false;
    std::vector<std::string> subdirs;
};

DirRead read_dir(const std::string& path) {
    DirRead r;
#ifdef FIDENNE_TEST_HOOKS
    // Simulates a mount stuck in the kernel: hold while the flag file exists.
    if (const char* f = std::getenv("FIDENNE_TEST_DISCOVER_HANG_FLAG"))
        while (fileops::access(f, F_OK) == 0) std::this_thread::sleep_for(std::chrono::milliseconds(50));
#endif
    DIR* d = ::opendir(path.c_str());
    if (!d) { r.err = errno; return r; }
    r.ok = true;
    size_t n = 0;
    errno = 0;
    while (dirent* e = ::readdir(d)) {
        const char* nm = e->d_name;
        if (nm[0] == 0 || std::strcmp(nm, ".") == 0 || std::strcmp(nm, "..") == 0) continue;
        if (++n > kMaxEntriesPerDir) { r.partial = true; break; }
        if (nm[0] == '.') continue;   // hidden, AppleDouble
        unsigned char t = e->d_type;
        if (t == DT_UNKNOWN) {   // some network filesystems: one lstat, never followed
            fileops::FileStat s{};
            if (fileops::lstat((path + "/" + nm).c_str(), &s) == 0) t = S_ISDIR(s.st_mode) ? DT_DIR : S_ISREG(s.st_mode) ? DT_REG : DT_LNK;
        }
        if (t == DT_DIR) {
            std::string name(nm);
            if (!is_discovery_skip_dir(name)) r.subdirs.push_back(std::move(name));
        } else if (t == DT_REG) {
            if (is_indexed_extension(nm)) ++r.audio; else ++r.other;
        }
    }
    ::closedir(d);
    std::sort(r.subdirs.begin(), r.subdirs.end());
    return r;
}

void walk(std::shared_ptr<State> st, DiscoverOptions o, int64_t deadline) {
    std::deque<int> prio, norm;
    std::map<int, int> cand_used;
    {
        std::lock_guard<std::mutex> g(st->m);
        for (int pass = 0; pass < 2; ++pass) {
            for (const std::string& b0 : pass == 0 ? o.bases : o.direct) {
                std::string b = b0;
                while (b.size() > 1 && b.back() == '/') b.pop_back();
                if (!fidenne::platform::is_absolute_path(b)) continue;
                Node n;
                n.path = b;
                n.name = b.substr(b.rfind('/') + 1);
                n.direct = pass == 1;
                st->nodes.push_back(std::move(n));
                norm.push_back(int(st->nodes.size()) - 1);
            }
        }
    }
    std::string trunc;
    bool node_cap_hit = false;
    while (!prio.empty() || !norm.empty()) {
        if (mono_ms() >= deadline) { trunc = "time"; break; }
        std::deque<int>& q = prio.empty() ? norm : prio;
        int idx = q.front();
        q.pop_front();

        std::string path;
        int depth;
        bool direct = false;
        {
            std::lock_guard<std::mutex> g(st->m);
            if (st->abandon) return;
            if (st->dirs >= o.max_dirs) { trunc = "dirs"; break; }
            Node& n = st->nodes[size_t(idx)];
            path = n.path;
            depth = n.depth;
            direct = n.direct;
            int anc = n.cand_anc;
            // Sampling inside a candidate is bounded so one big folder cannot eat the pass.
            if (anc >= 0 && anc != idx && cand_used[anc] >= kEvidenceDirsPerCandidate) {
                st->nodes[size_t(anc)].partial = true;
                continue;
            }
            if (anc >= 0) ++cand_used[anc];
            ++st->dirs;
        }
        DirRead r = read_dir(path);   // may block on a dead mount: no lock held
        if (!r.ok && direct) {
            // ~/Music of a home we may not enter is "not there", not "found but cannot read".
            fileops::FileStat ls{};
            if (fileops::lstat(path.c_str(), &ls) != 0) r.err = ENOENT;
        }

        std::lock_guard<std::mutex> g(st->m);
        if (st->abandon) return;
        {
            Node& n = st->nodes[size_t(idx)];
            n.opened = true;
            n.readable = r.ok;
            n.open_errno = r.err;
            n.audio = r.audio;
            n.other = r.other;
            n.partial = n.partial || r.partial;
        }
        if (!r.ok) continue;
        int cdepth = depth + 1;
        if (cdepth > o.max_depth + o.evidence_extra_depth) {
            if (!r.subdirs.empty()) st->nodes[size_t(idx)].partial = true;
            continue;
        }
        size_t other_cap = cdepth <= o.max_depth ? 128 : 6, others = 0, named = 0;
        for (const std::string& name : r.subdirs) {
            int nm = music_name_match(name);
            bool is_named = nm > 0 && cdepth <= o.max_depth;
            if (is_named ? named >= kMaxNamedChildren : others >= other_cap) { st->nodes[size_t(idx)].partial = true; continue; }
            if (st->nodes.size() >= size_t(o.max_nodes)) { st->nodes[size_t(idx)].partial = true; node_cap_hit = true; break; }
            (is_named ? named : others)++;
            Node c;
            c.path = path + (path == "/" ? "" : "/") + name;
            c.name = name;
            c.depth = cdepth;
            c.parent = idx;
            c.name_match = nm;
            int self = int(st->nodes.size());
            c.cand_anc = is_named ? self : st->nodes[size_t(idx)].cand_anc;
            (c.cand_anc >= 0 ? prio : norm).push_back(self);
            st->nodes.push_back(std::move(c));
        }
    }
    std::lock_guard<std::mutex> g(st->m);
    if (trunc.empty() && node_cap_hit) trunc = "dirs";
    st->trunc = trunc;
    st->done = true;
    st->cv.notify_all();
}

struct Agg { int64_t audio = 0, other = 0; bool complete = true, named_below = false; };

DiscoverResult finalize(const std::vector<Node>& nodes, const DiscoverOptions& o, int64_t dirs, int64_t elapsed, const std::string& trunc) {
    DiscoverResult res;
    res.dirs_visited = dirs;
    res.nodes = int64_t(nodes.size());
    res.elapsed_ms = elapsed;
    res.truncated = !trunc.empty();
    res.truncated_by = trunc;
    // Children always have a larger index than their parent: fold subtrees in reverse.
    std::vector<Agg> agg(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        agg[i].audio = nodes[i].audio;
        agg[i].other = nodes[i].other;
        agg[i].complete = nodes[i].opened && nodes[i].readable && !nodes[i].partial;
    }
    for (size_t i = nodes.size(); i-- > 0;) {
        int p = nodes[i].parent;
        if (p < 0) continue;
        agg[size_t(p)].audio += agg[i].audio;
        agg[size_t(p)].other += agg[i].other;
        agg[size_t(p)].complete = agg[size_t(p)].complete && agg[i].complete;
        if ((nodes[i].name_match > 0 && nodes[i].depth <= o.max_depth && storable_root_path(nodes[i].path)) || agg[i].named_below)
            agg[size_t(p)].named_below = true;
    }
    std::vector<std::vector<int>> kids(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) if (nodes[i].parent >= 0) kids[size_t(nodes[i].parent)].push_back(int(i));

    std::set<std::string> seen;
    std::vector<int> stack;
    for (size_t i = 0; i < nodes.size(); ++i) if (nodes[i].parent < 0) stack.push_back(int(i));
    std::reverse(stack.begin(), stack.end());
    while (!stack.empty()) {
        int i = stack.back();
        stack.pop_back();
        const Node& n = nodes[size_t(i)];
        const Agg& a = agg[size_t(i)];
        int64_t total = a.audio + a.other;
        bool mostly_audio = a.audio >= 3 && a.audio * 2 >= total;
        bool pick = false;
        if (n.direct) pick = !(n.opened && n.open_errno == ENOENT);   // ENOENT: not installed on this host
        else if (n.depth >= 1 && n.depth <= o.max_depth) pick = n.name_match > 0 || (mostly_audio && !a.named_below);
        pick = pick && storable_root_path(n.path);   // a name settings.json cannot hold: the folder around it may be offered
        if (pick) {
            if (!seen.insert(n.path).second) continue;
            DiscoverCandidate c;
            c.path = n.path;
            c.label = n.name;
            int nm = n.direct ? 2 : n.name_match;
            c.score = (nm == 2 ? kExactPts : nm == 1 ? kWordPts : 0) + (a.audio >= 1 ? kAudioPts : 0) + (mostly_audio ? kMostlyAudioPts : 0);
            c.strong = c.score >= kStrongPts;
            c.audio_sampled = a.audio;
            c.sample_complete = a.complete;
            c.readable = !(n.opened && !n.readable);
            res.candidates.push_back(std::move(c));
            continue;   // never look inside a candidate for more candidates
        }
        for (auto it = kids[size_t(i)].rbegin(); it != kids[size_t(i)].rend(); ++it) stack.push_back(*it);
    }
    std::stable_sort(res.candidates.begin(), res.candidates.end(), [](const DiscoverCandidate& x, const DiscoverCandidate& y) {
        if (x.score != y.score) return x.score > y.score;
        return x.path < y.path;
    });
    for (const Node& n : nodes) {
        if (!n.opened || n.readable || n.depth > o.max_depth || res.unreadable.size() >= kMaxUnreadable) continue;
        if (n.open_errno == ENOENT || n.open_errno == ENOTDIR) continue;
        res.unreadable.push_back({n.path, n.open_errno == EACCES || n.open_errno == EPERM ? "permission_denied" : "io_error"});
    }
    return res;
}

} // namespace

bool is_nas_system_dir(const std::string& name) {
    if (name.empty()) return false;
    if (name[0] == '.') return true;   // hidden: .snapshot, .snapshots, .@__thumb, .Trashes, .Spotlight-V100, ...
    std::string l = ascii_lower(name);
    for (const char* s : kSystemDirs) if (l == s) return true;
    return false;
}

bool is_discovery_skip_dir(const std::string& name) {
    if (is_nas_system_dir(name)) return true;
    std::string l = ascii_lower(name);
    for (const char* s : kDiscoveryOnlySkip) if (l == s) return true;
    return false;
}

int discover_abandoned_walkers() { return g_abandoned.load(); }

int music_name_match(const std::string& name) {
    if (name.empty()) return 0;
    std::string n = normalise_name(name);
    for (const char* e : kExactNames) if (n == e) return 2;
    for (const char* w : kWords) if (n.find(w) != std::string::npos) return 1;
    return 0;
}

namespace {

#ifdef FIDENNE_TEST_HOOKS
bool test_bases(DiscoverOptions& o) {
    const char* v = std::getenv("FIDENNE_TEST_DETECT_BASES");
    if (!v || !*v) return false;
    std::string s(v);
    size_t i = 0;
    while (i <= s.size()) {
#ifdef _WIN32
        size_t j = s.find(';', i);
#else
        size_t j = s.find(':', i);
#endif
        if (j == std::string::npos) j = s.size();
        if (j > i) o.bases.push_back(s.substr(i, j - i));
        i = j + 1;
    }
    return true;
}
#endif

// The localized music folder of the desktop user (~/음악, ~/Musik, ...): XDG_MUSIC_DIR in user-dirs.dirs.
std::string xdg_music_dir(const std::string& home) {
    const char* cfg = std::getenv("XDG_CONFIG_HOME");
    std::string dir = cfg && cfg[0] == '/' ? std::string(cfg) : home + "/.config";
    auto b = read_file_bounded(dir + "/user-dirs.dirs", 64 * 1024);
    if (!b) return "";
    std::string text(b->begin(), b->end());
    size_t p = 0;
    while (p < text.size()) {
        size_t e = text.find('\n', p);
        if (e == std::string::npos) e = text.size();
        std::string line = trim(std::string_view(text).substr(p, e - p));
        p = e + 1;
        if (line.compare(0, 14, "XDG_MUSIC_DIR=") != 0) continue;
        std::string v = line.substr(14);
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        if (v.compare(0, 6, "$HOME/") == 0) v = home + v.substr(5);
        if (v.empty() || v[0] != '/' || v.find("..") != std::string::npos) return "";
        return v;
    }
    return "";
}

} // namespace

DiscoverOptions default_discover_options() {
#ifdef _WIN32
    return desktop_discover_options();
#else
    DiscoverOptions o;
#ifdef FIDENNE_TEST_HOOKS
    if (test_bases(o)) return o;
#endif
    fileops::FileStat s{};
    if (fileops::stat("/nas", &s) == 0 && S_ISDIR(s.st_mode)) { o.bases = {"/nas"}; o.direct = {"/music"}; return o; }
    o.bases = {"/srv", "/mnt", "/media", "/share"};
    if (DIR* d = ::opendir("/")) {
        std::vector<std::string> vols;
        while (dirent* e = ::readdir(d))
            if (std::strncmp(e->d_name, "volume", 6) == 0) vols.push_back(std::string("/") + e->d_name);
        ::closedir(d);
        std::sort(vols.begin(), vols.end());
        o.bases.insert(o.bases.end(), vols.begin(), vols.end());
    }
    o.direct = {"/music"};
    if (const char* h = std::getenv("HOME"); h && h[0] == '/') o.direct.push_back(std::string(h) + "/Music");
    if (DIR* d = ::opendir("/home")) {
        std::vector<std::string> homes;
        while (dirent* e = ::readdir(d))
            if (e->d_name[0] != '.') homes.push_back(std::string("/home/") + e->d_name + "/Music");
        ::closedir(d);
        std::sort(homes.begin(), homes.end());
        o.direct.insert(o.direct.end(), homes.begin(), homes.end());
    }
    return o;
#endif
}

DiscoverOptions desktop_discover_options() {
    DiscoverOptions o;
#ifdef FIDENNE_TEST_HOOKS
    if (test_bases(o)) return o;
#endif
#ifdef _WIN32
    if (auto home = _wgetenv(L"USERPROFILE")) {
        if (auto path = platform::narrow(home)) {
            std::replace(path->begin(), path->end(), '\\', '/');
            o.direct.push_back(*path + "/Music");
        }
    }
#else
    if (const char* h = std::getenv("HOME"); h && h[0] == '/') {
        std::string home(h);
        o.direct.push_back(home + "/Music");
        std::string x = xdg_music_dir(home);
        if (!x.empty() && std::find(o.direct.begin(), o.direct.end(), x) == o.direct.end()) o.direct.push_back(x);
    }
#endif
#ifdef __APPLE__
    o.bases.push_back("/Volumes");
#endif
    return o;
}

DiscoverResult discover_music_folders(const DiscoverOptions& opts, const std::atomic<bool>* cancel) {
    int64_t t0 = mono_ms();
    if (g_abandoned.load() > 0) {   // an earlier pass is still blocked on a dead mount: do not add another thread
        DiscoverResult r;
        r.truncated = true;
        r.truncated_by = "stuck";
        return r;
    }
    auto st = std::make_shared<State>();
    std::thread([st, opts, t0] {
        walk(st, opts, t0 + opts.max_ms);
        std::lock_guard<std::mutex> g(st->m);
        if (st->abandon) --g_abandoned;   // the abandoned walker is gone
    }).detach();
    std::string trunc;
    std::vector<Node> nodes;
    int64_t dirs = 0;
    {
        std::unique_lock<std::mutex> lk(st->m);
        int64_t hard = t0 + opts.max_ms + 1500;
        while (!st->done) {
            if (cancel && cancel->load()) { trunc = "cancelled"; st->abandon = true; ++g_abandoned; break; }
            if (mono_ms() >= hard) { trunc = "time"; st->abandon = true; ++g_abandoned; break; }   // a read is stuck on a dead mount
            st->cv.wait_for(lk, std::chrono::milliseconds(50));
        }
        if (trunc.empty()) trunc = st->trunc;
        if (st->abandon) nodes = st->nodes;          // the walker may still be running: copy
        else nodes = std::move(st->nodes);           // finished: hand the buffer over, no copy
        dirs = st->dirs;
    }
    DiscoverResult res = finalize(nodes, opts, dirs, mono_ms() - t0, trunc);
    return res;
}

} // namespace fidenne
